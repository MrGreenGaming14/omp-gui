use super::pixel::{ACCEPTED, Framebuffer, KeyInput, LatencyMeter, Placement, Viewer, encoding_name, fit};
use super::code::{self, Code, Origin};
use super::deck::{self, Deck};
use super::{body, hint, warning};
use omgui_ui_kit::widgets::{badge, plain};
use omgui_ui_kit::Tone;
use omgui_ui_kit::style::{self, ButtonKind, Surface as Look};
use omgui_ui_kit::theme::{SpaceRole as Sp, TextRole, pad_x, sp};
use futures::Stream;
use iced::widget::image::Handle;
use iced::widget::{button, canvas, column, container, image, row, scrollable, space, stack, text};
use iced::{Center, ContentFit, Element, Fill, Point, Size, Task};
use omgui_contracts::surface::{Document, Encoding, Frame, Input, InputEvent, Modifiers, MouseButton, Rect, StreamInfo, Surface, SurfaceInfo, SurfaceMode, SurfaceUri};
use omgui_surfaces::{docs::{Fonts, Format, open_pages, source}, pixels::{Decoder, STILL_ENCODINGS, image_size}};
use std::sync::Arc;
use std::time::Instant;
use tokio::sync::{broadcast, mpsc};

const ZOOM: (f32, f32, f32) = (0.25, 4.0, 1.25);
const CLOSED: &str = "The surface closed";

#[derive(Clone, Debug)]
pub enum Message {
    Frame(Arc<Frame>),
    Lagged,
    StreamEnded,
    Panel(Size),
    Pointer { panel: Size, input: PointerInput },
    Modifiers(Modifiers),
    Key(KeyInput),
    Blur,
    /// The fetched document, already opened off the UI thread.
    Document(Result<Arc<Loaded>, String>),
    /// The file behind a document changed: fetch it again, keeping the old pages up until it arrives.
    Reload,
    DocumentScrolled { top: f32, viewport: Size },
    Zoom(Option<bool>),
    Failed(String),
    Done,
    /// Switches between the rendered view and the Code view.
    ToggleCode,
    Code(code::Message),
    /// The paged-document viewer.
    Deck(deck::Message),
}

#[derive(Clone, Debug, PartialEq)]
pub enum PointerInput {
    Moved(Point),
    Left,
    Button { at: Point, button: MouseButton, pressed: bool },
    Scroll { at: Point, dx: f32, dy: f32 },
}

#[derive(Copy, Clone, Debug, PartialEq)]
pub struct LocalCursor { pub at: Point, pub on_surface: Option<Point>, pub pressed: bool }

pub struct PixelMode {
    started: Instant,
    input: mpsc::UnboundedSender<InputEvent>,
    next_seq: u64,
    pub(crate) focused: bool,
    modifiers: Modifiers,
    held_keys: Vec<String>,
    buttons_held: u32,
    pub(crate) cursor: Option<LocalCursor>,
    pub(crate) panel: Size,
    meter: LatencyMeter,
    decoder: Decoder,
    size: (u32, u32),
    fb: Option<Framebuffer>,
    picture: Option<Handle>,
    last_seq: Option<u64>,
    last_encoding: Option<Encoding>,
    awaiting_keyframe: bool,
    asked_for_still: Option<Encoding>,
}

enum Doc {
    Loading,
    Image { handle: Handle, size: Size },
    Pages(Box<Deck>),
    Failed(String),
}

/// A fetched document, opened (parsed, every page read) off the UI thread.
#[derive(Clone, Debug)]
pub struct Loaded { document: Arc<Document>, content: Content }

#[derive(Clone, Debug)]
enum Content { Image { handle: Handle, size: Size }, Pages(Format, deck::Opened) }

impl Loaded {
    /// Opens `document`: slow (a parse and a read of every page), so never on the UI thread.
    fn open(document: Arc<Document>) -> Result<Self, String> {
        if document.mime.starts_with("image/") {
            let (w, h) = image_size(&document.data).map_err(|e| e.msg)?;
            let content = Content::Image { handle: Handle::from_bytes(document.data.clone()), size: Size::new(w as f32, h as f32) };
            return Ok(Self { document, content });
        }
        let format = Format::from_mime(&document.mime).or_else(|| Format::sniff(&document.data)).ok_or_else(|| format!("no viewer for {}", document.mime))?;
        let paged = open_pages(format, &document.data).map_err(|e| e.msg)?;
        let opened = deck::Opened::read(Arc::from(paged), format)?;
        Ok(Self { document, content: Content::Pages(format, opened) })
    }
}

pub struct DocumentMode { doc: Doc, fonts: Fonts, zoom: f32, top: f32, viewport: Size, scroll: iced::widget::Id, factor: f32 }
enum Mode { Pixel(Box<PixelMode>), Document(DocumentMode) }
pub struct State {
    pub info: SurfaceInfo,
    surface: Arc<dyn Surface>,
    notice: Option<String>,
    mode: Mode,
    /// The source behind the pixels, when there is one; its presence shows the Rendered / Code toggle.
    code: Option<Code>,
    showing_code: bool,
    _tasks: iced::task::Handle,
}

impl State {
    pub fn open(surface: Arc<dyn Surface>, fonts: &Fonts) -> (Self, Task<Message>) {
        let info = surface.info();
        let mut notice = None;
        let (mode, work) = match info.mode {
            SurfaceMode::Pixel => {
                let (input, inputs) = mpsc::unbounded_channel();
                let mut work = vec![Task::stream(deliver_input(surface.clone(), inputs))];
                match surface.frames() {
                    Ok(frames) => work.extend([Task::stream(frame_stream(frames)), keyframe(&surface), negotiate(&surface, ACCEPTED)]),
                    Err(e) => notice = Some(e.msg),
                }
                let mode = PixelMode {
                    started: Instant::now(), input, next_seq: 1, focused: false, modifiers: Modifiers::default(), held_keys: Vec::new(), buttons_held: 0, cursor: None,
                    panel: Size::ZERO, meter: LatencyMeter::default(), decoder: Decoder::default(), size: (info.width, info.height), fb: None, picture: None, last_seq: None,
                    last_encoding: None, awaiting_keyframe: false, asked_for_still: None,
                };
                (Mode::Pixel(Box::new(mode)), Task::batch(work))
            }
            SurfaceMode::Document => {

                let viewport = Size::new(info.width as f32, info.height as f32);
                let mode = DocumentMode { doc: Doc::Loading, fonts: fonts.clone(), zoom: 1.0, top: 0.0, viewport, scroll: iced::widget::Id::unique(), factor: 1.0 };
                (Mode::Document(mode), fetch(&surface))
            }
        };
        let (task, handle) = work.abortable();
        (Self { info, surface, notice, mode, code: None, showing_code: false, _tasks: handle.abort_on_drop() }, task)
    }

    pub fn uri(&self) -> &SurfaceUri { &self.info.uri }

    /// Gives the tab a source to show in its Code view.
    pub fn set_source(&mut self, origin: Origin) { self.code = Some(Code::new(origin)) }

    /// Renders documents for a window with `factor` device pixels per logical pixel.
    pub fn rescale(&mut self, factor: f32) -> Task<Message> {
        let Mode::Document(doc) = &mut self.mode else { return Task::none() };
        doc.factor = factor;
        if let Doc::Pages(deck) = &mut doc.doc { deck.rescale(factor).map(Message::Deck) } else { Task::none() }
    }

    pub fn code(&self) -> Option<&Code> { self.code.as_ref() }

    #[doc(hidden)]
    pub fn showing_code(&self) -> bool { self.showing_code }

    /// The page in view, for documents.
    #[doc(hidden)]
    pub fn page(&self) -> usize { if let Mode::Document(doc) = &self.mode { doc.page() } else { 0 } }

    #[doc(hidden)]
    pub fn deck(&self) -> Option<&Deck> { if let Mode::Document(DocumentMode { doc: Doc::Pages(deck), .. }) = &self.mode { Some(deck) } else { None } }

    pub fn update(&mut self, message: Message) -> (Task<Message>, Option<Encoding>) {
        match message {
            Message::ToggleCode => return (self.toggle_code(), None),
            Message::Code(message) => return (self.code.as_mut().map_or_else(Task::none, |code| code.update(message).map(Message::Code)), None),
            _ => {}
        }
        let mut sent = false;
        match (message, &mut self.mode) {
            (Message::StreamEnded, _) => self.notice = Some(CLOSED.to_owned()),
            (Message::Failed(message), _) => self.notice = Some(message),
            (Message::Frame(frame), Mode::Pixel(pixel)) => return pixel.on_frame(&frame, &self.surface, &mut self.notice),
            (Message::Lagged, Mode::Pixel(pixel)) => {
                if pixel.last_encoding.is_some_and(Encoding::is_video) {
                    pixel.awaiting_keyframe = true;
                    pixel.decoder.reset();
                }
                return (keyframe(&self.surface), None);
            }
            (Message::Panel(size), Mode::Pixel(pixel)) => {
                pixel.on_panel(size);
                sent = true;
            }
            (Message::Pointer { panel, input }, Mode::Pixel(pixel)) => {
                pixel.on_panel(panel);
                pixel.on_pointer(input);
                sent = true;
            }
            (Message::Modifiers(modifiers), Mode::Pixel(pixel)) => pixel.modifiers = modifiers,
            (Message::Key(key), Mode::Pixel(pixel)) => {
                if pixel.focused && let Some(input) = key.to_input(&mut pixel.held_keys) {
                    pixel.send(input, key.pressed);
                    sent = true;
                }
            }
            (Message::Blur, Mode::Pixel(pixel)) => pixel.focused = false,
            (Message::Reload, Mode::Document(_)) => return (fetch(&self.surface), None),
            (message, Mode::Document(doc)) => {
                match message {
                    Message::Document(loaded) => match loaded {
                        Ok(loaded) => {
                            let Loaded { document, content } = Arc::unwrap_or_clone(loaded);
                            // A reload keeps the reader on the page they were on.
                            let page = match &doc.doc { Doc::Pages(deck) => Some(deck.page()), _ => None };
                            self.notice = None;
                            doc.doc = match content {
                                Content::Image { handle, size } => Doc::Image { handle, size },
                                Content::Pages(format, opened) => {
                                    if source::has_source(format) { self.code = Some(Code::new(Origin::Document(format, document))) }
                                    Doc::Pages(Box::new(Deck::new(opened, doc.fonts.clone(), doc.viewport, doc.factor)))
                                }
                            };
                            if let Doc::Pages(deck) = &mut doc.doc {
                                let go = page.map(|page| deck.go(page).map(Message::Deck));
                                return (Task::batch(go.into_iter().chain([deck.refresh().map(Message::Deck)])), None);
                            }
                        }
                        Err(e) => (self.notice, doc.doc) = (Some(e.clone()), Doc::Failed(e)),
                    },
                    Message::DocumentScrolled { top, viewport } => match &mut doc.doc {
                        Doc::Pages(deck) => return (deck.update(deck::Message::Scrolled { top, viewport }).map(Message::Deck), None),
                        _ => (doc.top, doc.viewport) = (top, viewport),
                    },
                    Message::Deck(message) => {
                        let Doc::Pages(deck) = &mut doc.doc else { return (Task::none(), None) };
                        return (deck.update(message).map(Message::Deck), None);
                    }
                    Message::Zoom(Some(true)) => doc.zoom = (doc.zoom * ZOOM.2).min(ZOOM.1),
                    Message::Zoom(Some(false)) => doc.zoom = (doc.zoom / ZOOM.2).max(ZOOM.0),
                    Message::Zoom(None) => doc.zoom = 1.0,
                    _ => {}
                }
            }
            _ => {}
        }
        if sent && let Mode::Pixel(pixel) = &self.mode && pixel.input.is_closed() { self.notice = Some(CLOSED.to_owned()) }
        (Task::none(), None)
    }

    /// The tab; `blocked` when another layer (the command palette, an overlay) has the keyboard.
    pub fn view(&self, blocked: bool) -> Element<'_, Message> {
        if let Mode::Document(DocumentMode { doc: Doc::Pages(deck), .. }) = &self.mode && deck.presenting() && !self.showing_code {
            return deck.view(blocked).map(Message::Deck);
        }
        let name = container(body(&self.info.name).wrapping(text::Wrapping::None)).width(Fill).clip(true);
        let header = row![name].push(self.notice.as_deref().map(|notice| Element::from(warning(notice))));
        let toggle = self.code.as_ref().map(|_| {
            let choice = |label: &'static str, selected: bool| button(plain(label, TextRole::Caption)).on_press_maybe((!selected).then_some(Message::ToggleCode)).padding(pad_x(Sp::S)).style(style::button(ButtonKind::Row { selected }));
            Element::from(row![choice("Rendered", !self.showing_code), choice("Code", self.showing_code)].align_y(Center))
        });
        let (chips, body): (Vec<Element<'_, Message>>, Element<'_, Message>) = match (&self.mode, self.code.as_ref().filter(|_| self.showing_code)) {
            (_, Some(code)) => (Vec::new(), code.view().map(Message::Code)),
            (Mode::Pixel(pixel), None) => {
                let reading = pixel.meter.reading();
                let tone = if reading.is_some_and(|r| r.warning) { Tone::Warn } else { Tone::Faint };
                let latency = reading.map_or_else(|| "Latency -- ms".to_owned(), |r| format!("Latency {} ms, p95 {} ms", r.median_us.div_ceil(1000), r.p95_us.div_ceil(1000)));
                let stream = self.surface.stream().or_else(|| Some(StreamInfo { encoding: pixel.last_encoding?, encoder: String::new(), hardware: false }));
                (stream.map(|s| badge(stream_label(&s), Tone::Faint)).into_iter().chain([badge(latency, tone)]).collect(), pixel.view())
            }
            (Mode::Document(DocumentMode { doc: Doc::Pages(deck), .. }), None) => (Vec::new(), deck.view(blocked).map(Message::Deck)),
            (Mode::Document(doc), None) => {
                let zoom = |label: String, message| button(plain(label, TextRole::Label)).on_press(message).padding(pad_x(Sp::S)).style(style::button(ButtonKind::Row { selected: false }));
                let reset = zoom(format!("{:.0}%", doc.zoom * 100.0), Message::Zoom(None));
                (vec![row![zoom("−".into(), Message::Zoom(Some(false))), reset, zoom("+".into(), Message::Zoom(Some(true)))].align_y(Center).into()], doc.view(blocked))
            }
        };
        column![header.extend(chips).push(toggle).spacing(sp(Sp::S)).padding([sp(Sp::Xs), sp(Sp::M)]).align_y(Center), body].into()
    }

    /// Shows the Code view on the part behind the current page, or the rendered
    /// view on the page of the part last picked (else where it was).
    fn toggle_code(&mut self) -> Task<Message> {
        let Some(code) = &mut self.code else { return Task::none() };
        self.showing_code = !self.showing_code;
        if self.showing_code {
            let page = if let Mode::Document(doc) = &self.mode { doc.page() } else { 0 };
            return code.show(page).map(Message::Code);
        }
        let Mode::Document(DocumentMode { doc: Doc::Pages(deck), .. }) = &mut self.mode else { return Task::none() };
        let page = code.page().unwrap_or_else(|| deck.page());
        deck.go(page).map(Message::Deck)
    }
}

impl PixelMode {
    pub fn placement(&self) -> Option<Placement> {
        let (width, height) = self.fb.as_ref().map_or(self.size, |fb| (fb.width, fb.height));
        fit(width, height, self.panel)
    }

    fn send(&mut self, input: Input, measured: bool) {
        let (seq, sent_us) = (self.next_seq, u64::try_from(self.started.elapsed().as_micros()).unwrap_or(u64::MAX));
        self.next_seq += 1;
        if measured { self.meter.input_sent(seq, sent_us) }
        let _ = self.input.send(InputEvent { seq, sent_us, input });
    }

    fn on_panel(&mut self, size: Size) {
        if size == self.panel { return }
        self.panel = size;
        let (width, height) = (size.width.round() as u32, size.height.round() as u32);
        if width > 0 && height > 0 { self.send(Input::Resize { width, height }, false) }
    }

    fn on_pointer(&mut self, input: PointerInput) {
        let placement = self.placement();
        match input {
            PointerInput::Moved(at) => {
                let dragging = self.buttons_held > 0;
                let on_surface = placement.and_then(|p| if dragging { Some(p.to_surface_clamped(at)) } else { p.to_surface(at) });
                self.cursor = Some(LocalCursor { at, on_surface, pressed: dragging });
                if let Some(p) = on_surface { self.send(Input::MouseMove { x: p.x, y: p.y }, false) }
            }
            PointerInput::Left if self.buttons_held == 0 => self.cursor = None,
            PointerInput::Left => {}
            PointerInput::Button { at, button, pressed } => {
                self.focused |= pressed;
                let Some(target) = placement.and_then(|p| if pressed { p.to_surface(at) } else { Some(p.to_surface_clamped(at)) }) else { return };
                if pressed { self.buttons_held += 1; } else {
                    let Some(held) = self.buttons_held.checked_sub(1) else { return };
                    self.buttons_held = held;
                }
                self.cursor = Some(LocalCursor { at, on_surface: Some(target), pressed: self.buttons_held > 0 });
                self.send(Input::MouseButton { x: target.x, y: target.y, button, pressed, modifiers: self.modifiers }, pressed);
            }
            PointerInput::Scroll { at, dx, dy } => {
                let Some((p, target)) = placement.and_then(|p| Some((p, p.to_surface(at)?))) else { return };
                let (dx, dy) = (p.to_surface_len(dx), p.to_surface_len(dy));
                self.send(Input::Scroll { x: target.x, y: target.y, dx, dy, modifiers: self.modifiers }, true);
            }
        }
    }

    fn on_frame(&mut self, frame: &Frame, surface: &Arc<dyn Surface>, notice: &mut Option<String>) -> (Task<Message>, Option<Encoding>) {
        let none = || (Task::none(), None);
        if self.last_seq.is_some_and(|last| frame.seq <= last) { return none() }
        let video = frame.encoding.is_video();
        if !ACCEPTED.contains(&frame.encoding) {
            *notice = Some(format!("{} video can't be shown here, asked for PNG, JPEG or RGBA", encoding_name(frame.encoding)));
            if self.asked_for_still.replace(frame.encoding) == Some(frame.encoding) { return none() }
            return (negotiate(surface, &STILL_ENCODINGS), Some(frame.encoding));
        }
        if video && self.awaiting_keyframe && !frame.keyframe { return none() }
        let mut task = Task::none();
        if self.fb.as_ref().is_none_or(|fb| (fb.width, fb.height) != (frame.width, frame.height)) {
            let Some(fb) = Framebuffer::new(frame.width, frame.height) else {
                *notice = Some(format!("a {}x{} frame is too large", frame.width, frame.height));
                return none();
            };
            self.fb = Some(fb);
            if frame.region != (Rect { x: 0, y: 0, width: frame.width, height: frame.height }) && !frame.keyframe { task = keyframe(surface) }
        }
        let Some(fb) = self.fb.as_mut() else { return (task, None) };
        self.picture = None;
        let (width, height) = (fb.width, fb.height);
        match self.decoder.apply(frame, fb.pixels_mut(), width, height) {
            Ok(shown) => {
                (self.last_seq, self.last_encoding, self.awaiting_keyframe) = (Some(frame.seq), Some(frame.encoding), false);
                if shown {
                    self.meter.frame_shown(frame.input_seq, u64::try_from(self.started.elapsed().as_micros()).unwrap_or(u64::MAX));
                    if notice.as_deref().is_some_and(|notice| notice != CLOSED) { *notice = None }
                }
            }
            Err(e) => {
                *notice = Some(e.msg);
                if video {
                    self.decoder.reset();
                    self.awaiting_keyframe = true;
                    task = keyframe(surface);
                }
            }
        }
        if self.last_seq.is_some() { self.picture = Some(fb.handle()) }
        (task, None)
    }

    fn view(&self) -> Element<'_, Message> {
        let picture: Element<'_, Message> = match &self.picture {
            Some(handle) => image::Image::new(handle.clone()).width(Fill).height(Fill).content_fit(ContentFit::Contain).expand(true).into(),
            None => space().width(Fill).height(Fill).into(),
        };
        stack![picture, canvas(Viewer(self)).width(Fill).height(Fill)].clip(true).into()
    }
}

fn stream_label(stream: &StreamInfo) -> String {
    let encoding = encoding_name(stream.encoding);
    if !stream.encoding.is_video() || stream.encoder.is_empty() { return encoding.to_owned() }
    format!("{encoding} · {} · {}", stream.encoder, if stream.hardware { "hardware" } else { "software" })
}

impl DocumentMode {
    /// The page in view.
    fn page(&self) -> usize { if let Doc::Pages(deck) = &self.doc { deck.page() } else { 0 } }

    fn view(&self, blocked: bool) -> Element<'_, Message> {
        let page = |size: &Size, handle: Option<&Handle>| -> Element<'_, Message> {
            let (w, h) = (size.width * self.zoom, size.height * self.zoom);
            match handle {
                Some(handle) => image(handle.clone()).width(w).height(h).into(),
                None => container(space()).width(w).height(h).style(style::container(Look::Well)).into(),
            }
        };
        let content: Element<'_, Message> = match &self.doc {
            Doc::Loading => return container(hint("Loading")).center(Fill).into(),
            Doc::Failed(e) => return container(warning(e.as_str())).center(Fill).into(),
            Doc::Image { handle, size } => page(size, Some(handle)),
            Doc::Pages(deck) => return deck.view(blocked).map(Message::Deck),
        };
        let both = scrollable::Direction::Both { vertical: scrollable::Scrollbar::default(), horizontal: scrollable::Scrollbar::default() };
        scrollable(content)
            .id(self.scroll.clone())
            .direction(both)
            .style(style::scrollbar)
            .on_scroll(|v| Message::DocumentScrolled { top: v.absolute_offset().y, viewport: v.bounds().size() })
            .width(Fill)
            .height(Fill)
            .into()
    }
}

fn call<T>(f: impl Future<Output = omgui_util::error::Result<T>> + Send + 'static) -> Task<Message> {
    Task::future(async move { f.await.map_or_else(|e| Message::Failed(e.msg), |_| Message::Done) })
}

/// Fetches the document and opens it off the UI thread.
fn fetch(surface: &Arc<dyn Surface>) -> Task<Message> {
    let source = surface.clone();
    Task::future(async move {
        let loaded = match source.document().await {
            Ok(document) => tokio::task::spawn_blocking(move || Loaded::open(Arc::new(document))).await.unwrap_or_else(|e| Err(format!("opening the document failed: {e}"))),
            Err(e) => Err(e.msg),
        };
        Message::Document(loaded.map(Arc::new))
    })
}

fn negotiate(surface: &Arc<dyn Surface>, accepted: &'static [Encoding]) -> Task<Message> {
    let surface = surface.clone();
    call(async move { surface.negotiate(accepted).await })
}

fn keyframe(surface: &Arc<dyn Surface>) -> Task<Message> {
    let surface = surface.clone();
    call(async move { surface.request_keyframe().await })
}

fn frame_stream(frames: broadcast::Receiver<Arc<Frame>>) -> impl Stream<Item = Message> {
    futures::stream::unfold(Some(frames), |frames| async move {
        let mut frames = frames?;
        match frames.recv().await {
            Ok(frame) => Some((Message::Frame(frame), Some(frames))),
            Err(broadcast::error::RecvError::Lagged(_)) => Some((Message::Lagged, Some(frames))),
            Err(broadcast::error::RecvError::Closed) => Some((Message::StreamEnded, None)),
        }
    })
}

fn deliver_input(surface: Arc<dyn Surface>, inputs: mpsc::UnboundedReceiver<InputEvent>) -> impl Stream<Item = Message> {
    futures::stream::unfold((surface, inputs), |(surface, mut inputs)| async move {
        loop {
            let event = inputs.recv().await?;
            if let Err(e) = surface.input(event).await { return Some((Message::Failed(e.msg), (surface, inputs))) }
        }
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use iced_test::selector::Candidate;
    use std::fmt::Write;

    // The right pane of a 1440×900 window: 30% of the area beside the sidebar, less the pane dividers.
    const DOCK: Size = Size::new(344.0, 840.0);

    fn open_pdf() -> (tokio::runtime::Runtime, State) {
        let stream = "BT /F1 20 Tf 30 740 Td (Hello from a PDF) Tj ET";
        let objects = [
            "<< /Type /Catalog /Pages 2 0 R >>",
            "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
            "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Resources << /Font << /F1 4 0 R >> >> /Contents 5 0 R >>",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>",
            &format!("<< /Length {} >>\nstream\n{stream}\nendstream", stream.len()),
        ];
        let mut pdf = String::from("%PDF-1.4\n");
        let mut xref = String::from("xref\n0 6\n0000000000 65535 f \n");
        for (i, object) in objects.into_iter().enumerate() {
            writeln!(xref, "{:010} 00000 n ", pdf.len()).unwrap();
            writeln!(pdf, "{} 0 obj\n{object}\nendobj", i + 1).unwrap();
        }
        let start = pdf.len();
        write!(pdf, "{xref}trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n{start}\n%%EOF\n").unwrap();
        let dir = tempfile::tempdir().unwrap();
        let path = dir.path().join("example.pdf");
        std::fs::write(&path, pdf).unwrap();
        let rt = tokio::runtime::Builder::new_current_thread().enable_all().build().unwrap();
        let fonts = Fonts::none();
        let surface = rt.block_on(omgui_surfaces::docs::DocsServer::new(fonts.clone()).open_file(path)).unwrap();
        let (mut tab, task) = State::open(Arc::new(surface), &fonts);
        settle(&rt, &mut tab, task);
        (rt, tab)
    }

    fn settle(rt: &tokio::runtime::Runtime, tab: &mut State, task: Task<Message>) {
        use futures::StreamExt;
        let mut tasks = vec![task];
        rt.block_on(async {
            while let Some(task) = tasks.pop() {
                let Some(mut stream) = iced_runtime::task::into_stream(task) else { continue };
                while let Some(action) = stream.next().await {
                    if let iced_runtime::Action::Output(message) = action {
                        tasks.push(tab.update(message).0);
                    }
                }
            }
        });
    }

    #[test]
    fn pdf_at_default_dock_width_fits_search_and_prioritizes_source() {
        let (rt, mut tab) = open_pdf();
        let mut rendered = iced_test::Simulator::with_size(iced::Settings::default(), DOCK, tab.view(false));
        let search = rendered.find(|candidate: Candidate<'_>| match candidate {
            Candidate::TextInput { visible_bounds, .. } => visible_bounds,
            _ => None,
        }).unwrap();
        rendered.click("Code").unwrap(); // lint:allow
        for message in rendered.into_messages() {
            let (task, _) = tab.update(message);
            settle(&rt, &mut tab, task);
        }
        let mut code = iced_test::Simulator::with_size(iced::Settings::default(), DOCK, tab.view(false));
        let list = code.find(|candidate: Candidate<'_>| match candidate {
            Candidate::Scrollable { visible_bounds, .. } => visible_bounds,
            _ => None,
        }).unwrap();
        let source = code.find(|candidate: Candidate<'_>| match candidate {
            Candidate::Focusable { visible_bounds, .. } => visible_bounds,
            _ => None,
        }).unwrap();
        let tokens = omgui_ui_kit::theme::tokens();
        let needed = omgui_ui_kit::text::measure_text_width("Search", tokens.text(TextRole::Body), tokens.font(TextRole::Body)) // lint:allow
            + style::input_padding(sp(Sp::Xs)).x();
        assert!(search.width >= needed && source.width > list.width,
            "search: {}px (needs {needed}px); source: {}px, parts: {}px", search.width, source.width, list.width);
    }
}
