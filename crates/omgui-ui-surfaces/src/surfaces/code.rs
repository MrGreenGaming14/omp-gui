//! The read-only Code view of a Surfaces tab: the source behind its pixels.

use super::{hint, warning};
use crate::editor::VIEW_MAX;
use omgui_ui_kit::style::{self, ButtonKind};
use omgui_ui_kit::text::format_bytes;
use omgui_ui_kit::theme::{SpaceRole as Sp, TextRole, pad_x, sp, text_size, tokens};
use omgui_ui_kit::widgets::{plain, width_responsive};
use iced::widget::text_editor::{Action, Content};
use iced::widget::{button, column, container, row, rule, scrollable, text_editor};
use iced::{Element, Fill, Task};
use omgui_contracts::surface::{Document, SurfaceUri};
use omgui_surfaces::SurfaceHub;
use omgui_surfaces::docs::{Format, source};
use std::path::PathBuf;
use std::sync::Arc;

const PART_LIST_WIDTH: f32 = 240.0;

/// Where a tab's source comes from.
#[derive(Clone)]
pub enum Origin {
    /// A packaged or paged document: its parts (OOXML) or pages (PDF).
    Document(Format, Arc<Document>),
    /// A text file on disk shown rendered, e.g. a `file://` HTML page.
    File(PathBuf),
    /// A browser page: its source as served.
    Page(Arc<SurfaceHub>, SurfaceUri),
    /// An HTML resource held in memory, e.g. an MCP app's.
    Html(Arc<str>),
}

/// What to show when (re)loading a document's source.
#[derive(Clone, Debug)]
pub enum Target { Page(usize), Part(String) }

#[derive(Clone, Debug)]
pub enum Message {
    Loaded(u64, Arc<Loaded>),
    Pick(String),
    Action(Action),
    OpenInEditor,
}

#[derive(Clone, Debug)]
pub struct Loaded {
    parts: Option<Vec<(String, &'static str)>>,
    part: Option<String>,
    page: Option<usize>,
    language: &'static str,
    text: Result<String, String>,
}

enum Body { Idle, Loading, Text(Content), Failed(String) }

pub struct Code {
    origin: Origin,
    parts: Vec<(String, &'static str)>,
    part: Option<String>,
    /// The page the shown part belongs to, if any.
    page: Option<usize>,
    language: &'static str,
    body: Body,
    generation: u64,
}

impl Code {
    pub fn new(origin: Origin) -> Self {
        Self { origin, parts: Vec::new(), part: None, page: None, language: "txt", body: Body::Idle, generation: 0 }
    }

    /// The file `Open in editor` opens, for text-backed sources.
    pub fn file(&self) -> Option<&PathBuf> { if let Origin::File(path) = &self.origin { Some(path) } else { None } }

    /// The page of the part last shown, to scroll to when switching back.
    pub fn page(&self) -> Option<usize> { self.page }

    #[doc(hidden)]
    pub fn part(&self) -> Option<&str> { self.part.as_deref() }

    #[doc(hidden)]
    pub fn shown(&self) -> Option<String> { if let Body::Text(content) = &self.body { Some(content.text()) } else { None } }

    /// Called when the Code view is shown on `page` of the rendered view: loads
    /// the part behind it, or the whole source the first time for non-documents.
    pub fn show(&mut self, page: usize) -> Task<Message> {
        let loaded = !matches!(self.body, Body::Idle | Body::Failed(_));
        match &self.origin {
            Origin::Document(..) if !(loaded && self.page == Some(page)) => self.load(Target::Page(page)),
            Origin::Document(..) => Task::none(),
            _ if loaded => Task::none(),
            _ => self.load(Target::Page(page)),
        }
    }

    pub fn update(&mut self, message: Message) -> Task<Message> {
        match message {
            Message::Loaded(generation, loaded) if generation == self.generation => {
                let loaded = Arc::unwrap_or_clone(loaded);
                if let Some(parts) = loaded.parts { self.parts = parts }
                (self.part, self.page, self.language) = (loaded.part, loaded.page, loaded.language);
                self.body = match loaded.text {
                    Ok(text) => Body::Text(Content::with_text(&text)),
                    Err(error) => Body::Failed(error),
                };
            }
            Message::Loaded(..) | Message::OpenInEditor => {}
            Message::Pick(part) => if self.part.as_deref() != Some(part.as_str()) { return self.load(Target::Part(part)) },
            Message::Action(action) => if !action.is_edit() && let Body::Text(content) = &mut self.body { content.perform(action) },
        }
        Task::none()
    }

    fn load(&mut self, target: Target) -> Task<Message> {
        self.generation = self.generation.wrapping_add(1);
        // Until the new part lands, switching back keeps the rendered view where it is, not on the old part's page.
        (self.body, self.page) = (Body::Loading, None);
        let generation = self.generation;
        let done = move |loaded: Loaded| Message::Loaded(generation, Arc::new(loaded));
        let whole = |language, text: Result<String, String>| Loaded { parts: None, part: None, page: None, language, text: text.and_then(limit) };
        match self.origin.clone() {
            Origin::Document(format, document) => {
                let known = (!self.parts.is_empty()).then(|| self.parts.clone());
                Task::perform(blocking(move || document_source(format, &document.data, known, target)), done)
            }
            Origin::File(path) => {
                let language = path.extension().map_or("txt", |ext| if ext.eq_ignore_ascii_case("svg") { "xml" } else if ext.eq_ignore_ascii_case("md") || ext.eq_ignore_ascii_case("markdown") { "md" } else { "html" });
                Task::perform(blocking(move || whole(language, read_text(&path))), done)
            }
            Origin::Page(hub, uri) => Task::perform(async move { whole("html", hub.page_source(&uri).await.map_err(|e| e.msg)) }, done),
            Origin::Html(html) => Task::perform(blocking(move || whole("html", Ok(html.to_string()))), done),
        }
    }

    pub fn view(&self) -> Element<'_, Message> {
        if self.parts.len() < 2 { self.view_at(0.0) } else { width_responsive(move |width| self.view_at(width)) }
    }

    fn view_at(&self, width: f32) -> Element<'_, Message> {
        let body: Element<'_, Message> = match &self.body {
            Body::Idle | Body::Loading => container(hint("Loading source")).center(Fill).into(),
            Body::Failed(error) => container(warning(error.as_str())).center(Fill).into(),
            Body::Text(content) => text_editor(content)
                .on_action(Message::Action)
                .highlight_with::<iced::highlighter::Highlighter>(iced::highlighter::Settings { theme: iced::highlighter::Theme::Base16Ocean, token: self.language.to_owned() }, crate::editor::highlight)
                .font(tokens().font(TextRole::Mono))
                .size(text_size(TextRole::Label))
                .height(Fill)
                .into(),
        };
        let body = column![].push(self.file().map(|_| row![button(plain("Open in editor", TextRole::Caption)).on_press(Message::OpenInEditor).padding(pad_x(Sp::S)).style(style::button(ButtonKind::Ghost))])).push(body).spacing(sp(Sp::Xs));
        if self.parts.len() < 2 { return container(body).padding(sp(Sp::S)).height(Fill).into() }
        let parts = column(self.parts.iter().map(|(name, _)| {
            let selected = self.part.as_deref() == Some(name.as_str());
            button(plain(name.as_str(), TextRole::Caption)).on_press(Message::Pick(name.clone())).width(Fill).padding(pad_x(Sp::S)).style(style::button(ButtonKind::Row { selected })).into()
        }));
        let list = scrollable(parts).style(style::scrollbar).width(PART_LIST_WIDTH.min(width / 3.0)).height(Fill);
        row![list, rule::vertical(1).style(style::rule), container(body).padding(sp(Sp::S)).width(Fill).height(Fill)].into()
    }
}

async fn blocking<T: Send + 'static>(f: impl FnOnce() -> T + Send + 'static) -> T {
    tokio::task::spawn_blocking(f).await.expect("the source loader panicked")
}

fn limit(text: String) -> Result<String, String> {
    if text.len() as u64 > VIEW_MAX { return Err(format!("The source is {}, over {}; no text view", format_bytes(text.len() as u64), format_bytes(VIEW_MAX))) }
    Ok(text)
}

fn read_text(path: &PathBuf) -> Result<String, String> {
    let size = std::fs::metadata(path).map_err(|e| format!("Can't read {}: {e}", path.display()))?.len();
    if size > VIEW_MAX { return Err(format!("{} is {}, over {}; no text view", path.display(), format_bytes(size), format_bytes(VIEW_MAX))) }
    let bytes = std::fs::read(path).map_err(|e| format!("Can't read {}: {e}", path.display()))?;
    String::from_utf8(bytes).map_err(|_| format!("{} isn't UTF-8 text", path.display()))
}

fn document_source(format: Format, bytes: &[u8], known: Option<Vec<(String, &'static str)>>, target: Target) -> Loaded {
    let fresh = known.is_none();
    let parts = match known {
        Some(parts) => parts,
        None => match source::parts(format, bytes) {
            Ok(parts) => parts.into_iter().map(|part| (part.name, part.language)).collect(),
            Err(e) => return Loaded { parts: None, part: None, page: None, language: "txt", text: Err(e.msg) },
        },
    };
    let part = match target {
        Target::Part(part) => Some(part),
        Target::Page(page) => source::part_for_page(format, bytes, page).or_else(|| parts.first().map(|(name, _)| name.clone())),
    };
    let language = part.as_deref().and_then(|part| parts.iter().find(|(name, _)| name == part)).map_or("txt", |(_, language)| match *language { "text" => "txt", other => other });
    let text = part.as_deref().map_or_else(|| Err("This document has no source parts".to_owned()), |part| source::part_text(format, bytes, part).map_err(|e| e.msg));
    let page = part.as_deref().and_then(|part| source::page_for_part(format, bytes, part));
    Loaded { parts: fresh.then_some(parts), part, page, language, text }
}
