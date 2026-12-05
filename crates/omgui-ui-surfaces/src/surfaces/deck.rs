//! Paged documents in a surface tab: scroll and single-page views with zoom, a thumbnail rail,
//! search, links, speaker notes and the slide show. Every render runs off the UI thread.

mod transition;

use super::{document_palette, hint, warning};
use omgui_ui_kit::Tone;
use omgui_ui_kit::style::{self, ButtonKind, Surface as Look};
use omgui_ui_kit::theme::{AlphaRole, ColorRole as C, SpaceRole as Sp, TextRole, for_theme, pad_x, sp};
use omgui_ui_kit::widgets::{field, label, plain, width_responsive};
use bytes::Bytes;
use iced::keyboard::{self, key::Named};
use iced::widget::canvas::{self, Action, Event, Stroke};
use iced::widget::image::Handle;
use iced::widget::{button, column, container, image, row, scrollable, space, stack};
use iced::{Center, Element, Fill, Point, Rectangle, Renderer, Size, Task, Theme, mouse};
use omgui_surfaces::docs::{DataQuery, Fonts, Format, LinkTarget, PageAnimation, PageLink, Paged, RenderOpts, Rgba, Transition, TransitionKind};
use serde_json::Value;
use std::collections::{HashMap, HashSet};
use std::ops::Range;
use std::sync::Arc;
use std::time::{Duration, Instant};

const LOOKAHEAD: usize = 1;
const RAIL_LOOKAHEAD: usize = 2;
const THUMB_WIDTH: f32 = 144.0;
/// Height of a rail entry's caption, for working out which thumbnails are in view.
const CAPTION: f32 = 20.0;
const NOTES_HEIGHT: f32 = 120.0;
const CACHE_BYTES: usize = 192 << 20;
/// The most pixels one render holds; deeper zoom stretches it.
const MAX_PIXELS: f32 = 16_000_000.0;
const FRAME: Duration = Duration::from_millis(33);
const ZOOM: (f32, f32, f32) = (0.1, 8.0, 1.25);
const NOT_ANIMATED: &str = " (not animated)";
const DIMMED: f32 = 0.35;

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Layout { Scroll, Single }

#[derive(Copy, Clone, Debug, PartialEq)]
pub enum Zoom { Fit, Scale(f32) }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum ZoomChange { In, Out, Fit, Actual }

#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Key { Home, End, PageUp, PageDown, Left, Right, Up, Down, Space, Enter, Escape, Backspace, Digit(u8) }

/// A rendered page: its image handle and the pixels behind it (transitions composite from them).
#[derive(Clone, Debug)]
pub struct Picture { handle: Handle, width: u32, height: u32, pixels: Bytes }

impl Picture {
    fn new(rgba: Rgba) -> Self {
        let pixels = Bytes::from(rgba.data);
        Self { handle: Handle::from_rgba(rgba.width, rgba.height, pixels.clone()), width: rgba.width, height: rgba.height, pixels }
    }

    fn source(&self) -> transition::Source<'_> { transition::Source { width: self.width, height: self.height, pixels: &self.pixels } }
}

/// A page and its render scale (device pixels per page point) in hundredths.
type RenderKey = (usize, u32);

fn quantize(scale: f32) -> u32 { (scale * 100.0).round().max(1.0) as u32 }

/// `scale`, lowered so a page of `size` points renders to at most `MAX_PIXELS`.
fn capped(size: Size, scale: f32) -> f32 {
    let area = (size.width * size.height).max(1.0);
    if area * scale * scale > MAX_PIXELS { (MAX_PIXELS / area).sqrt() } else { scale }
}

/// One search match: a page, and the line on it in page points when the page lays its text out.
#[derive(Clone, Debug, PartialEq)]
pub struct Hit { pub page: usize, pub rect: Option<Rectangle> }

#[derive(Clone, Debug)]
pub enum Message {
    Scrolled { top: f32, viewport: Size },
    RailScrolled { top: f32, viewport: Size },
    /// The size of the single-page or slide-show stage.
    Stage(Size),
    Layout(Layout),
    Zoom(ZoomChange),
    Go(usize),
    Rendered(RenderKey, Result<Picture, String>),
    Focus(bool),
    Key(Key),
    Search(String),
    Found(u64, Vec<Hit>),
    /// The next (`true`) or previous search match.
    Hit(bool),
    Link(LinkTarget),
    Notes,
    Play,
    Advance,
    Back,
    Exit,
    Frame { generation: u64, elapsed: u32, picture: Result<Picture, String> },
}

/// Renders kept for the rail and the views, evicting the least recently used past `budget` bytes.
struct Cache { budget: usize, used: usize, clock: u64, entries: HashMap<RenderKey, (Picture, u64)> }

impl Cache {
    fn new(budget: usize) -> Self { Self { budget, used: 0, clock: 0, entries: HashMap::new() } }

    fn get(&self, key: RenderKey) -> Option<&Picture> { self.entries.get(&key).map(|(p, _)| p) }

    /// The render of `page` closest to the wanted scale, shown stretched while the right one renders.
    fn nearest(&self, (page, scale): RenderKey) -> Option<&Picture> {
        self.entries.iter().filter(|((p, _), _)| *p == page).min_by_key(|((_, s), _)| s.abs_diff(scale)).map(|(_, (p, _))| p)
    }

    fn touch(&mut self, key: RenderKey) -> bool {
        self.clock += 1;
        self.entries.get_mut(&key).map(|entry| entry.1 = self.clock).is_some()
    }

    /// Adds `picture`, evicting the least recently used renders past the budget but never one in `keep` (the views show those).
    fn insert(&mut self, key: RenderKey, picture: Picture, keep: &HashSet<RenderKey>) {
        self.clock += 1;
        self.used += picture.pixels.len();
        if let Some((old, _)) = self.entries.insert(key, (picture, self.clock)) { self.used -= old.pixels.len() }
        while self.used > self.budget {
            let Some(oldest) = self.entries.iter().filter(|(k, _)| **k != key && !keep.contains(k)).min_by_key(|(_, (_, used))| *used).map(|(k, _)| *k) else { break };
            if let Some((old, _)) = self.entries.remove(&oldest) { self.used -= old.pixels.len() }
        }
    }
}

#[derive(Clone)]
struct Page { size: Size, hidden: bool, notes: Option<String>, notices: Vec<String>, links: Vec<PageLink>, animation: PageAnimation }

/// A paged document with everything the deck shows about its pages read, which is slow: build it off the UI thread.
#[derive(Clone)]
pub struct Opened { paged: Arc<dyn Paged>, format: Format, pages: Vec<Page> }

impl std::fmt::Debug for Opened {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result { f.debug_struct("Opened").field("format", &self.format).field("pages", &self.pages.len()).finish() }
}

impl Opened {
    /// Reads every page's size, visibility, notes, notices, links and builds.
    pub fn read(paged: Arc<dyn Paged>, format: Format) -> Result<Self, String> {
        let pages = (0..paged.page_count())
            .map(|i| {
                let size = paged.page_size(i).map_err(|e| e.msg)?;
                let (hidden, notes, notices, links) = (paged.hidden(i), paged.notes(i), paged.notices(i), paged.links(i));
                Ok(Page { size: Size::new(size.width, size.height), hidden, notes, notices, links, animation: paged.animation(i).unwrap_or_default() })
            })
            .collect::<Result<Vec<_>, String>>()?;
        Ok(Self { paged, format, pages })
    }
}

#[derive(Default)]
struct Search { query: String, generation: u64, hits: Vec<Hit>, at: Option<usize>, done: bool }

/// The slide show: one slide at a time, stepping through its builds.
struct Show {
    slide: usize,
    animation: PageAnimation,
    /// Click steps complete on this slide.
    step: usize,
    run: Option<Run>,
    picture: Option<Picture>,
    generation: u64,
    requested: Instant,
}

/// A running transition (with the outgoing slide's image) or build step.
struct Run { started: Instant, duration: u32, transition: Option<(Transition, Picture)> }

pub struct Deck {
    paged: Arc<dyn Paged>,
    /// A presentation: the rail, notes and slide show apply.
    slides: bool,
    fonts: Fonts,
    opts: RenderOpts,
    pages: Vec<Page>,
    layout: Layout,
    zoom: Zoom,
    current: usize,
    top: f32,
    viewport: Size,
    rail_top: f32,
    rail_viewport: Size,
    stage: Size,
    scroll: iced::widget::Id,
    rail: iced::widget::Id,
    cache: Cache,
    /// The renders the views and rail show now; the cache keeps them.
    wanted: HashSet<RenderKey>,
    pending: HashSet<RenderKey>,
    /// Device pixels per logical pixel of the window showing the deck.
    factor: f32,
    error: Option<String>,
    search: Search,
    typed: String,
    focused: bool,
    notes: bool,
    show: Option<Show>,
    generation: u64,
}

impl Deck {
    /// The deck for a document read off the UI thread; reads nothing from it here.
    pub fn new(opened: Opened, fonts: Fonts, viewport: Size, factor: f32) -> Self {
        let Opened { paged, format, pages } = opened;
        Self {
            paged, slides: format == Format::Pptx, fonts, opts: RenderOpts { palette: document_palette(), ..RenderOpts::default() }, pages, layout: Layout::Scroll, zoom: Zoom::Scale(1.0),
            current: 0, top: 0.0, viewport, rail_top: 0.0, rail_viewport: viewport, stage: viewport, scroll: iced::widget::Id::unique(), rail: iced::widget::Id::unique(),
            cache: Cache::new(CACHE_BYTES), wanted: HashSet::new(), pending: HashSet::new(), factor: factor.max(0.1), error: None, search: Search::default(), typed: String::new(), focused: false,
            notes: true, show: None, generation: 0,
        }
    }

    /// Renders for a window with `factor` device pixels per logical pixel from now on.
    pub fn rescale(&mut self, factor: f32) -> Task<Message> {
        let factor = factor.max(0.1);
        if factor == self.factor { return Task::none() }
        self.factor = factor;
        if self.show.as_ref().is_some_and(|show| show.run.is_none()) { return self.frame() }
        self.refresh()
    }

    /// The cache key for `page` shown at `scale` logical pixels per point: device pixels, capped.
    fn render_key(&self, page: usize, scale: f32) -> RenderKey { (page, quantize(capped(self.pages[page].size, scale * self.factor))) }

    /// The page in view: the current one, or the first one showing in the scroll view.
    pub fn page(&self) -> usize { self.show.as_ref().map_or(self.current, |show| show.slide) }

    pub fn presenting(&self) -> bool { self.show.is_some() }

    pub fn update(&mut self, message: Message) -> Task<Message> {
        match message {
            Message::Scrolled { top, viewport } => {
                (self.top, self.viewport) = (top, viewport);
                if self.layout == Layout::Scroll { self.current = self.scrolled_page() }
            }
            Message::RailScrolled { top, viewport } => (self.rail_top, self.rail_viewport) = (top, viewport),
            Message::Stage(size) => {
                if size == self.stage { return Task::none() }
                self.stage = size;
                if self.show.as_ref().is_some_and(|show| show.run.is_none()) { return self.frame() }
            }
            Message::Layout(layout) => {
                if layout == self.layout { return Task::none() }
                self.layout = layout;
                self.zoom = if layout == Layout::Single { Zoom::Fit } else { Zoom::Scale(1.0) };
                return self.go(self.current);
            }
            Message::Zoom(change) => {
                let scale = self.scale();
                self.zoom = match change {
                    ZoomChange::In => Zoom::Scale((scale * ZOOM.2).min(ZOOM.1)),
                    ZoomChange::Out => Zoom::Scale((scale / ZOOM.2).max(ZOOM.0)),
                    ZoomChange::Fit => Zoom::Fit,
                    ZoomChange::Actual => Zoom::Scale(1.0),
                };
                if self.layout == Layout::Scroll { return self.go(self.current) }
            }
            Message::Go(page) => {
                self.focused = true;
                return self.go(page);
            }
            Message::Rendered(key, picture) => {
                self.pending.remove(&key);
                match picture {
                    Ok(picture) => self.cache.insert(key, picture, &self.wanted),
                    Err(e) => self.error = Some(e),
                }
                return Task::none();
            }
            Message::Focus(focused) => {
                self.focused = focused;
                return Task::none();
            }
            Message::Key(key) => return self.key(key),
            Message::Search(query) => return self.find(query),
            Message::Found(generation, hits) => {
                if generation != self.search.generation { return Task::none() }
                (self.search.hits, self.search.done) = (hits, true);
                self.search.at = self.search.hits.iter().position(|hit| hit.page >= self.current).or((!self.search.hits.is_empty()).then_some(0));
                if let Some(hit) = self.search.at.map(|at| self.search.hits[at].page) { return self.go(hit) }
            }
            Message::Hit(forward) => {
                let count = self.search.hits.len();
                if count == 0 { return Task::none() }
                let at = match self.search.at { Some(at) if forward => (at + 1) % count, Some(at) => (at + count - 1) % count, None => 0 };
                self.search.at = Some(at);
                return self.go(self.search.hits[at].page);
            }
            Message::Link(LinkTarget::Page(page)) => {
                if self.show.is_some() { return self.enter(page.min(self.pages.len().saturating_sub(1)), true) }
                return self.go(page);
            }
            // Web links are the app's to open.
            Message::Link(LinkTarget::Url(_)) => return Task::none(),
            Message::Notes => self.notes = !self.notes,
            Message::Play => return self.play(),
            // Clicks on the show step it; they land inside the deck, so it has the keyboard again.
            Message::Advance => {
                self.focused = true;
                return self.advance();
            }
            Message::Back => {
                self.focused = true;
                return self.back();
            }
            Message::Exit => return self.exit(),
            Message::Frame { generation, elapsed, picture } => return self.framed(generation, elapsed, picture),
        }
        self.refresh()
    }

    /// Asks for the renders the views and rail need and doesn't have; never renders here.
    pub fn refresh(&mut self) -> Task<Message> {
        if self.show.is_some() || self.pages.is_empty() { return Task::none() }
        let scale = self.scale();
        let len = self.pages.len();
        let mut wanted: Vec<RenderKey> = match self.layout {
            Layout::Scroll => {
                let visible = self.visible();
                (visible.start.saturating_sub(LOOKAHEAD)..(visible.end + LOOKAHEAD).min(len)).map(|i| self.render_key(i, scale)).collect()
            }
            Layout::Single => (self.current.saturating_sub(LOOKAHEAD)..(self.current + LOOKAHEAD + 1).min(len)).map(|i| self.render_key(i, scale)).collect(),
        };
        if self.slides {
            let heights = self.pages.iter().map(|p| thumb_height(p.size) + CAPTION);
            let visible = visible_pages(heights, sp(Sp::S), self.rail_top, self.rail_top + self.rail_viewport.height.max(1.0));
            wanted.extend((visible.start.saturating_sub(RAIL_LOOKAHEAD)..(visible.end + RAIL_LOOKAHEAD).min(len)).map(|i| self.render_key(i, thumb_scale(self.pages[i].size))));
        }
        self.wanted = wanted.iter().copied().collect();
        wanted.retain(|key| !self.cache.touch(*key) && self.pending.insert(*key));
        let renders: Vec<Task<Message>> = wanted.into_iter().map(|key| self.render(key)).collect();
        Task::batch(renders)
    }

    fn render(&self, key: RenderKey) -> Task<Message> {
        let (paged, fonts, opts) = (Arc::clone(&self.paged), self.fonts.clone(), self.opts.clone());
        let work = move || paged.render(key.0, key.1 as f32 / 100.0, &fonts, &opts).map(Picture::new).map_err(|e| e.msg);
        Task::perform(blocking(work), move |picture| Message::Rendered(key, picture))
    }

    /// Pixels per page point in the current view.
    fn scale(&self) -> f32 {
        let scale = match self.zoom {
            Zoom::Scale(scale) => scale,
            Zoom::Fit => match self.layout {
                Layout::Scroll => {
                    let widest = self.pages.iter().map(|p| p.size.width).fold(1.0, f32::max);
                    (self.viewport.width - sp(Sp::L)) / widest
                }
                Layout::Single => self.pages.get(self.current).map_or(1.0, |p| fit_scale(self.stage, p.size)),
            },
        };
        scale.clamp(ZOOM.0, ZOOM.1)
    }

    fn visible(&self) -> Range<usize> {
        let scale = self.scale();
        visible_pages(self.pages.iter().map(|p| p.size.height * scale), sp(Sp::S), self.top, self.top + self.viewport.height.max(1.0))
    }

    fn scrolled_page(&self) -> usize { self.visible().start.min(self.pages.len().saturating_sub(1)) }

    /// The scroll offset that puts `page` at the top of the scroll view.
    fn page_top(&self, page: usize) -> f32 {
        let scale = self.scale();
        self.pages.iter().take(page).map(|p| p.size.height * scale + sp(Sp::S)).sum()
    }

    /// Shows `page`, scrolling the view and rail to it.
    pub fn go(&mut self, page: usize) -> Task<Message> {
        if self.pages.is_empty() { return Task::none() }
        self.current = page.min(self.pages.len() - 1);
        self.typed.clear();
        let mut tasks = Vec::new();
        if self.layout == Layout::Scroll {
            self.top = self.page_top(self.current);
            tasks.push(scroll_to(&self.scroll, self.top));
        }
        if self.slides {
            let at: f32 = self.pages.iter().take(self.current).map(|p| thumb_height(p.size) + CAPTION + sp(Sp::S)).sum();
            let height = thumb_height(self.pages[self.current].size) + CAPTION;
            if at < self.rail_top || at + height > self.rail_top + self.rail_viewport.height {
                self.rail_top = at;
                tasks.push(scroll_to(&self.rail, at));
            }
        }
        tasks.push(self.refresh());
        Task::batch(tasks)
    }

    fn key(&mut self, key: Key) -> Task<Message> {
        if let Key::Digit(digit) = key {
            self.typed.push(char::from(b'0' + digit));
            return Task::none();
        }
        if key == Key::Backspace && self.typed.pop().is_some() { return Task::none() }
        if key == Key::Enter && let Ok(number) = std::mem::take(&mut self.typed).parse::<usize>() {
            let page = number.clamp(1, self.pages.len().max(1)) - 1;
            return if self.show.is_some() { self.enter(page, true) } else { self.go(page) };
        }
        self.typed.clear();
        if self.show.is_some() {
            return match key {
                Key::Right | Key::Down | Key::PageDown | Key::Space | Key::Enter => self.advance(),
                Key::Left | Key::Up | Key::PageUp | Key::Backspace => self.back(),
                Key::Escape => self.exit(),
                Key::Home => self.visible_slide(0, true).map_or_else(Task::none, |first| self.enter(first, false)),
                Key::End => self.visible_slide(self.pages.len().saturating_sub(1), false).map_or_else(Task::none, |last| self.enter(last, false)),
                Key::Digit(_) => Task::none(),
            };
        }
        let last = self.pages.len().saturating_sub(1);
        match key {
            Key::Home => self.go(0),
            Key::End => self.go(last),
            Key::PageUp | Key::Left | Key::Up | Key::Backspace => self.go(self.current.saturating_sub(1)),
            Key::PageDown | Key::Right | Key::Down | Key::Space => self.go((self.current + 1).min(last)),
            Key::Escape if !self.search.query.is_empty() => self.find(String::new()),
            Key::Enter | Key::Escape | Key::Digit(_) => Task::none(),
        }
    }

    fn find(&mut self, query: String) -> Task<Message> {
        self.search.generation += 1;
        (self.search.query, self.search.hits, self.search.at, self.search.done) = (query, Vec::new(), None, false);
        let needle = self.search.query.trim().to_lowercase();
        if needle.is_empty() { return Task::none() }
        let (paged, generation) = (Arc::clone(&self.paged), self.search.generation);
        Task::perform(blocking(move || find(&*paged, &needle)), move |hits| Message::Found(generation, hits.unwrap_or_default()))
    }

    // The slide show.

    /// The first slide shown in a show at or after (`forward`) or before `from`, skipping hidden ones.
    fn visible_slide(&self, from: usize, forward: bool) -> Option<usize> {
        if forward { (from..self.pages.len()).find(|&i| !self.pages[i].hidden) } else { (0..=from.min(self.pages.len().checked_sub(1)?)).rev().find(|&i| !self.pages[i].hidden) }
    }

    fn play(&mut self) -> Task<Message> {
        let Some(first) = self.visible_slide(self.current, true).or_else(|| self.visible_slide(0, true)) else { return Task::none() };
        self.focused = true;
        self.show = Some(Show { slide: first, animation: PageAnimation::default(), step: 0, run: None, picture: None, generation: 0, requested: Instant::now() });
        self.enter(first, false)
    }

    /// Opens `slide` in the show, with its transition from the slide showing when `transition`.
    fn enter(&mut self, slide: usize, transition: bool) -> Task<Message> {
        let animation = self.pages[slide].animation.clone();
        let Some(show) = &mut self.show else { return Task::none() };
        let from = transition.then(|| show.picture.take()).flatten();
        let into = animation.transition.filter(|t| t.kind != TransitionKind::Cut && t.duration_ms > 0);
        (show.slide, show.step, show.run) = (slide, 0, None);
        show.animation = animation;
        if let (Some(into), Some(from)) = (into, from) {
            show.run = Some(Run { started: Instant::now(), duration: into.duration_ms, transition: Some((into, from)) });
        } else {
            start_auto(show);
        }
        self.frame()
    }

    fn advance(&mut self) -> Task<Message> {
        let Some(show) = &mut self.show else { return Task::none() };
        if let Some(run) = show.run.take() {
            // A click finishes what runs; builds that follow on their own still play.
            if run.transition.is_none() { show.step += 1 }
            start_auto(show);
            return self.frame();
        }
        if show.step < show.animation.steps.len() {
            start_step(show);
            return self.frame();
        }
        let after = show.slide + 1;
        let next = self.visible_slide(after, true);
        next.map_or_else(Task::none, |next| self.enter(next, true))
    }

    fn back(&mut self) -> Task<Message> {
        let Some(show) = &mut self.show else { return Task::none() };
        show.run = None;
        if show.step > 0 {
            show.step -= 1;
            return self.frame();
        }
        let Some(previous) = show.slide.checked_sub(1).and_then(|before| self.visible_slide(before, false)) else { return self.frame() };
        let animation = self.pages[previous].animation.clone();
        let Some(show) = &mut self.show else { return Task::none() };
        (show.slide, show.step) = (previous, animation.steps.len());
        show.animation = animation;
        self.frame()
    }

    fn exit(&mut self) -> Task<Message> {
        let Some(show) = self.show.take() else { return Task::none() };
        self.go(show.slide)
    }

    /// Renders the show's next frame off the UI thread; an older request still running is dropped when it lands.
    fn frame(&mut self) -> Task<Message> {
        self.generation += 1;
        let (generation, stage) = (self.generation, self.stage);
        let Some(show) = &mut self.show else { return Task::none() };
        let due = show.requested + FRAME;
        let delay = if show.run.is_some() { due.saturating_duration_since(Instant::now()) } else { Duration::ZERO };
        (show.generation, show.requested) = (generation, Instant::now() + delay);
        let size = self.pages[show.slide].size;
        let (paged, fonts, opts) = (Arc::clone(&self.paged), self.fonts.clone(), self.opts.clone());
        let (slide, step, scale) = (show.slide, show.step, capped(size, fit_scale(stage, size) * self.factor));
        let run = show.run.as_ref().map(|run| (run.started, run.duration, run.transition.clone()));
        let work = move || -> Result<(u32, Picture), String> {
            let Some((started, duration, into)) = run else { return paged.render_frame(slide, scale, &fonts, &opts, step, 0).map(|f| (0, Picture::new(f))).map_err(|e| e.msg) };
            let elapsed = u32::try_from(started.elapsed().as_millis()).unwrap_or(u32::MAX).min(duration);
            let frame = match &into {
                Some((into, from)) => {
                    let to = paged.render_frame(slide, scale, &fonts, &opts, 0, 0).map_err(|e| e.msg)?;
                    transition::composite(from.source(), to, into, elapsed as f32 / duration.max(1) as f32)
                }
                None => paged.render_frame(slide, scale, &fonts, &opts, step, elapsed).map_err(|e| e.msg)?,
            };
            Ok((elapsed, Picture::new(frame)))
        };
        Task::perform(
            async move {
                if !delay.is_zero() { tokio::time::sleep(delay).await }
                blocking(work).await
            },
            move |frame| match frame {
                Ok((elapsed, picture)) => Message::Frame { generation, elapsed, picture: Ok(picture) },
                Err(e) => Message::Frame { generation, elapsed: 0, picture: Err(e) },
            },
        )
    }

    fn framed(&mut self, generation: u64, elapsed: u32, picture: Result<Picture, String>) -> Task<Message> {
        let Some(show) = self.show.as_mut().filter(|show| show.generation == generation) else { return Task::none() };
        match picture {
            Ok(picture) => show.picture = Some(picture),
            Err(e) => {
                self.error = Some(e);
                if let Some(show) = &mut self.show { show.run = None }
                return Task::none();
            }
        }
        let Some(run) = &show.run else { return Task::none() };
        if elapsed < run.duration { return self.frame() }
        let finished = show.run.take().expect("a run is in progress");
        if finished.transition.is_none() { show.step += 1 }
        start_auto(show);
        self.frame()
    }

    /// Effects of the step showing that the show can't animate.
    fn unanimated(&self) -> Vec<&str> {
        let Some(show) = &self.show else { return Vec::new() };
        let step = match &show.run {
            Some(run) if run.transition.is_none() => Some(show.step),
            _ => show.step.checked_sub(1),
        };
        step.and_then(|step| show.animation.steps.get(step))
            .map(|step| step.summary.iter().filter_map(|effect| effect.strip_suffix(NOT_ANIMATED)).collect())
            .unwrap_or_default()
    }

    // Views.

    /// The deck; `blocked` when another layer (the command palette, an overlay) has the keyboard.
    pub fn view(&self, blocked: bool) -> Element<'_, Message> {
        let keys = canvas::Canvas::new(Keys { focused: self.focused && !blocked }).width(Fill).height(Fill);
        let body: Element<'_, Message> = match &self.show {
            Some(show) => self.show_view(show),
            None => {
                let main = match self.layout { Layout::Scroll => self.scroll_view(), Layout::Single => self.single_view() };
                let mut content = column![width_responsive(move |width| self.toolbar(width)), main].push(self.error.as_deref().map(|e| Element::from(container(warning(e)).padding(pad_x(Sp::M)))));
                let notices = &self.pages[self.current].notices;
                if !notices.is_empty() {
                    content = content.push(container(warning(format!("Not shown on this page: {}", notices.join("; ")))).padding(pad_x(Sp::M)));
                }
                if self.slides && self.notes { content = content.push(self.notes_view()) }
                if self.slides { row![self.rail_view(), content.width(Fill)].into() } else { content.into() }
            }
        };
        stack![keys, body].into()
    }

    fn toolbar(&self, width: f32) -> Element<'_, Message> {
        let compact = width < 600.0;
        let chip = |label: String, selected: bool, on: Option<Message>| button(plain(label, TextRole::Caption)).on_press_maybe(on).padding(pad_x(Sp::S)).style(style::button(ButtonKind::Row { selected }));
        let layouts = row![
            chip("Scroll".into(), self.layout == Layout::Scroll, Some(Message::Layout(Layout::Scroll))),
            chip("Single".into(), self.layout == Layout::Single, Some(Message::Layout(Layout::Single))),
        ];
        let zoom = row![
            chip("−".into(), false, Some(Message::Zoom(ZoomChange::Out))),
            chip(format!("{:.0}%", self.scale() * 100.0), false, Some(Message::Zoom(ZoomChange::Actual))),
            chip("+".into(), false, Some(Message::Zoom(ZoomChange::In))),
            chip("Fit".into(), self.zoom == Zoom::Fit, Some(Message::Zoom(ZoomChange::Fit))),
        ]
        .align_y(Center);
        let position = if self.typed.is_empty() { format!("{} / {}", self.current + 1, self.pages.len()) } else { format!("Go to {}", self.typed) };
        let s = &self.search;
        let found = match (s.query.trim().is_empty(), s.done, s.at) {
            (true, ..) => String::new(),
            (false, false, _) => "Searching".into(),
            (false, true, Some(at)) => format!("{} of {}", at + 1, s.hits.len()),
            (false, true, None) => "No matches".into(),
        };
        let any = !s.hits.is_empty();
        let hits = row![
            chip("↑".into(), false, any.then_some(Message::Hit(false))),
            chip("↓".into(), false, any.then_some(Message::Hit(true))),
        ].spacing(sp(Sp::S)).align_y(Center);
        let mut bar = row![layouts, zoom, label(position, TextRole::Caption, Tone::Muted)]
            .push((!compact).then(|| space().width(Fill)))
            .push(field("Search", &s.query, Message::Search).on_submit(Message::Hit(true)).width(if compact { 160 } else { 200 }))
            .push(hits)
            .push((!found.is_empty()).then(|| Element::from(label(found, TextRole::Caption, Tone::Muted))));
        if self.slides {
            bar = bar.push(chip("Notes".into(), self.notes, Some(Message::Notes))).push(chip("Play".into(), false, Some(Message::Play)));
        }
        let bar = bar.width(Fill).spacing(sp(Sp::S)).align_y(Center);
        let bar: Element<'_, Message> = if compact { bar.wrap().into() } else { bar.into() };
        container(bar).padding([sp(Sp::Xs), sp(Sp::M)]).into()
    }

    fn picture(&self, page: usize, scale: f32) -> Option<&Picture> {
        let key = self.render_key(page, scale);
        self.cache.get(key).or_else(|| self.cache.nearest(key))
    }

    fn page_canvas(&self, page: usize, scale: f32, report: bool) -> canvas::Canvas<Slide<'_>, Message> {
        canvas::Canvas::new(Slide { deck: self, page, picture: self.picture(page, scale), report, presenting: false })
    }

    fn scroll_view(&self) -> Element<'_, Message> {
        let scale = self.scale();
        let pages = self.pages.iter().enumerate().map(|(i, p)| self.page_canvas(i, scale, false).width(p.size.width * scale).height(p.size.height * scale).into());
        let both = scrollable::Direction::Both { vertical: scrollable::Scrollbar::default(), horizontal: scrollable::Scrollbar::default() };
        scrollable(column(pages).spacing(sp(Sp::S)))
            .id(self.scroll.clone())
            .direction(both)
            .style(style::scrollbar)
            .on_scroll(|v| Message::Scrolled { top: v.absolute_offset().y, viewport: v.bounds().size() })
            .width(Fill)
            .height(Fill)
            .into()
    }

    fn single_view(&self) -> Element<'_, Message> {
        let scale = self.scale();
        match self.zoom {
            Zoom::Fit => self.page_canvas(self.current, scale, true).width(Fill).height(Fill).into(),
            Zoom::Scale(_) => {
                let size = self.pages[self.current].size;
                let page = self.page_canvas(self.current, scale, false).width(size.width * scale).height(size.height * scale);
                let both = scrollable::Direction::Both { vertical: scrollable::Scrollbar::default(), horizontal: scrollable::Scrollbar::default() };
                scrollable(page).direction(both).style(style::scrollbar).width(Fill).height(Fill).into()
            }
        }
    }

    fn rail_view(&self) -> Element<'_, Message> {
        let items = self.pages.iter().enumerate().map(|(i, page)| {
            let height = thumb_height(page.size);
            let opacity = if page.hidden { DIMMED } else { 1.0 };
            let thumb: Element<'_, Message> = match self.picture(i, thumb_scale(page.size)) {
                Some(picture) => image(picture.handle.clone()).width(THUMB_WIDTH).height(height).opacity(opacity).into(),
                None => container(space()).width(THUMB_WIDTH).height(height).style(style::container(Look::Well)).into(),
            };
            let caption = if page.hidden { format!("{} (hidden)", i + 1) } else { (i + 1).to_string() };
            let caption = label(caption, TextRole::Caption, if page.hidden { Tone::Faint } else { Tone::Muted });
            button(column![thumb, caption].spacing(sp(Sp::Xs)))
                .on_press(Message::Go(i))
                .padding(sp(Sp::Xs))
                .style(style::button(ButtonKind::Row { selected: i == self.current }))
                .into()
        });
        scrollable(column(items).spacing(sp(Sp::S)).padding(sp(Sp::S)))
            .id(self.rail.clone())
            .style(style::scrollbar)
            .on_scroll(|v| Message::RailScrolled { top: v.absolute_offset().y, viewport: v.bounds().size() })
            .width(THUMB_WIDTH + 2.0 * (sp(Sp::S) + sp(Sp::Xs)) + sp(Sp::S))
            .height(Fill)
            .into()
    }

    fn notes_view(&self) -> Element<'_, Message> {
        let notes: Element<'_, Message> = match &self.pages[self.current].notes {
            Some(notes) => label(notes.as_str(), TextRole::Body, Tone::Normal).into(),
            None => hint("No speaker notes").into(),
        };
        container(scrollable(container(notes).padding(sp(Sp::S)).width(Fill)).style(style::scrollbar))
            .height(NOTES_HEIGHT)
            .width(Fill)
            .style(style::container(Look::Well))
            .into()
    }

    fn show_view<'a>(&'a self, show: &'a Show) -> Element<'a, Message> {
        let slide = canvas::Canvas::new(Slide { deck: self, page: show.slide, picture: show.picture.as_ref(), report: true, presenting: true }).width(Fill).height(Fill);
        let effects = self.unanimated();
        let mut bar = row![label(format!("Slide {} of {}", show.slide + 1, self.pages.len()), TextRole::Caption, Tone::Muted)].spacing(sp(Sp::M)).align_y(Center);
        if !effects.is_empty() { bar = bar.push(warning(format!("Not animated: {}", effects.join(", ")))) }
        if let Some(e) = &self.error { bar = bar.push(warning(e.as_str())) }
        bar = bar.push(space().width(Fill)).push(hint("Space or click: next, ←: back, Esc: exit"));
        column![slide, container(bar).padding([sp(Sp::Xs), sp(Sp::M)])].into()
    }

    #[cfg(test)]
    fn rail_entries(&self) -> Vec<(usize, bool)> { self.pages.iter().enumerate().map(|(i, p)| (i, p.hidden)).collect() }

    #[doc(hidden)]
    pub fn links(&self, page: usize) -> &[PageLink] { &self.pages[page].links }
}

/// Starts the next build step when it starts on its own.
fn start_auto(show: &mut Show) {
    if show.run.is_none() && show.animation.steps.get(show.step).is_some_and(|step| step.auto) { start_step(show) }
}

fn start_step(show: &mut Show) {
    let duration = show.animation.steps.get(show.step).map_or(0, |step| step.duration_ms);
    show.run = Some(Run { started: Instant::now(), duration, transition: None });
}

async fn blocking<T: Send + 'static>(work: impl FnOnce() -> Result<T, String> + Send + 'static) -> Result<T, String> {
    tokio::task::spawn_blocking(work).await.unwrap_or_else(|e| Err(format!("the render failed: {e}")))
}

fn scroll_to(id: &iced::widget::Id, y: f32) -> Task<Message> {
    iced::widget::operation::scroll_to(id.clone(), iced::widget::operation::AbsoluteOffset { x: None, y: Some(y) })
}

fn thumb_scale(size: Size) -> f32 { THUMB_WIDTH / size.width.max(1.0) }

fn thumb_height(size: Size) -> f32 { size.height * thumb_scale(size) }

fn fit_scale(stage: Size, page: Size) -> f32 { (stage.width / page.width.max(1.0)).min(stage.height / page.height.max(1.0)).max(0.01) }

/// Where a page of `page` points is drawn inside `bounds`: as large as fits, centred.
fn fit_rect(bounds: Size, page: Size) -> Rectangle {
    let scale = fit_scale(bounds, page);
    let size = Size::new(page.width * scale, page.height * scale);
    Rectangle::new(Point::new((bounds.width - size.width) / 2.0, (bounds.height - size.height) / 2.0), size)
}

/// The top-most link at `at` (page points).
fn link_at(links: &[PageLink], at: Point) -> Option<&PageLink> {
    links.iter().rev().find(|l| at.x >= l.x && at.x <= l.x + l.width && at.y >= l.y && at.y <= l.y + l.height)
}

pub(super) fn visible_pages(heights: impl IntoIterator<Item = f32>, gap: f32, top: f32, bottom: f32) -> Range<usize> {
    let (mut y, mut first, mut end) = (0.0, None, 0);
    for (i, h) in heights.into_iter().enumerate() {
        if y >= bottom { break }
        if y + h > top {
            first.get_or_insert(i);
            end = i + 1;
        }
        y += h + gap;
    }
    first.map_or(0..0, |first| first..end)
}

/// Pages whose text contains `needle` (lowercase), with the matching laid-out lines when the page has them.
fn find(paged: &dyn Paged, needle: &str) -> Result<Vec<Hit>, String> {
    let mut hits = Vec::new();
    for page in 0..paged.page_count() {
        let text = paged.query(&DataQuery::Text { page: Some(page) }).and_then(Result::ok).map_or_else(String::new, |value| page_text(&value));
        if !text.to_lowercase().contains(needle) { continue }
        let lines: Vec<Hit> = paged
            .text_boxes(page)
            .into_iter()
            .filter(|line| line.text.to_lowercase().contains(needle))
            .map(|line| Hit { page, rect: Some(Rectangle::new(Point::new(line.x, line.y), Size::new(line.width, line.height))) })
            .collect();
        if lines.is_empty() { hits.push(Hit { page, rect: None }) } else { hits.extend(lines) }
    }
    Ok(hits)
}

/// The searchable text of a page's `text` query: a slide's title, body and notes, else every string in it.
fn page_text(value: &Value) -> String {
    match value {
        Value::String(s) => s.clone(),
        Value::Array(items) => items.iter().map(page_text).collect::<Vec<_>>().join("\n"),
        Value::Object(map) if map.contains_key("title") || map.contains_key("body") => ["title", "body", "notes"].iter().filter_map(|k| map.get(*k)).map(page_text).collect::<Vec<_>>().join("\n"),
        Value::Object(map) => map.values().map(page_text).collect::<Vec<_>>().join("\n"),
        _ => String::new(),
    }
}

fn map_key(key: &keyboard::Key) -> Option<Key> {
    Some(match key {
        keyboard::Key::Named(named) => match named {
            Named::Home => Key::Home,
            Named::End => Key::End,
            Named::PageUp => Key::PageUp,
            Named::PageDown => Key::PageDown,
            Named::ArrowLeft => Key::Left,
            Named::ArrowRight => Key::Right,
            Named::ArrowUp => Key::Up,
            Named::ArrowDown => Key::Down,
            Named::Space => Key::Space,
            Named::Enter => Key::Enter,
            Named::Escape => Key::Escape,
            Named::Backspace => Key::Backspace,
            _ => return None,
        },
        keyboard::Key::Character(c) if c.as_str() == " " => Key::Space,
        keyboard::Key::Character(c) => match c.as_bytes() {
            [digit @ b'0'..=b'9'] => Key::Digit(digit - b'0'),
            _ => return None,
        },
        keyboard::Key::Unidentified => return None,
    })
}

/// Takes the keyboard while the deck has focus; a click inside the deck gives it focus, one outside takes it away.
struct Keys { focused: bool }

impl canvas::Program<Message> for Keys {
    type State = ();

    fn update(&self, _: &mut (), event: &Event, bounds: Rectangle, cursor: mouse::Cursor) -> Option<Action<Message>> {
        match event {
            Event::Mouse(mouse::Event::ButtonPressed(_)) => {
                let inside = cursor.land().is_over(bounds);
                (inside != self.focused).then(|| Action::publish(Message::Focus(inside)))
            }
            Event::Keyboard(keyboard::Event::KeyPressed { key, modifiers, .. }) if self.focused && !(modifiers.control() || modifiers.alt() || modifiers.logo()) => {
                map_key(key).map(|key| Action::publish(Message::Key(key)).and_capture())
            }
            _ => None,
        }
    }

    fn draw(&self, _: &(), _: &Renderer, _: &Theme, _: Rectangle, _: mouse::Cursor) -> Vec<canvas::Geometry> { Vec::new() }
}

/// One page (or the show's frame) with its search highlights and clickable links.
struct Slide<'a> { deck: &'a Deck, page: usize, picture: Option<&'a Picture>, report: bool, presenting: bool }

impl Slide<'_> {
    /// The page's place in `bounds`, and pixels per page point.
    fn placed(&self, bounds: Size) -> (Rectangle, f32) {
        let size = self.deck.pages[self.page].size;
        let rect = fit_rect(bounds, size);
        (rect, rect.width / size.width.max(1.0))
    }

    fn link_under(&self, bounds: Rectangle, cursor: mouse::Cursor) -> Option<&PageLink> {
        let at = cursor.position_in(bounds)?;
        let (rect, scale) = self.placed(bounds.size());
        link_at(&self.deck.pages[self.page].links, Point::new((at.x - rect.x) / scale, (at.y - rect.y) / scale))
    }
}

impl canvas::Program<Message> for Slide<'_> {
    type State = ();

    fn update(&self, _: &mut (), event: &Event, bounds: Rectangle, cursor: mouse::Cursor) -> Option<Action<Message>> {
        if self.report && bounds.size() != self.deck.stage && bounds.width > 0.0 && bounds.height > 0.0 {
            return Some(Action::publish(Message::Stage(bounds.size())));
        }
        match event {
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)) => {
                if let Some(link) = self.link_under(bounds, cursor) { return Some(Action::publish(Message::Link(link.target.clone())).and_capture()) }
                (self.presenting && cursor.is_over(bounds)).then(|| Action::publish(Message::Advance).and_capture())
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Right)) if self.presenting && cursor.is_over(bounds) => Some(Action::publish(Message::Back).and_capture()),
            _ => None,
        }
    }

    fn draw(&self, _: &(), renderer: &Renderer, theme: &Theme, bounds: Rectangle, _: mouse::Cursor) -> Vec<canvas::Geometry> {
        let mut frame = canvas::Frame::new(renderer, bounds.size());
        let t = for_theme(theme);
        // A slide show sits on black whatever the theme, like PowerPoint's presenter view.
        if self.presenting { frame.fill_rectangle(Point::ORIGIN, bounds.size(), iced::Color::BLACK) } // lint:allow
        let (rect, scale) = self.placed(bounds.size());
        match self.picture {
            Some(picture) => frame.draw_image(rect, canvas::Image::new(picture.handle.clone())),
            None => frame.fill_rectangle(rect.position(), rect.size(), t.color(C::Raised)),
        }
        if !self.presenting {
            let current = self.deck.search.at.map(|at| &self.deck.search.hits[at]);
            for hit in self.deck.search.hits.iter().filter(|hit| hit.page == self.page) {
                let Some(line) = hit.rect else { continue };
                let at = Point::new(rect.x + line.x * scale, rect.y + line.y * scale);
                let size = Size::new(line.width * scale, line.height * scale);
                frame.fill_rectangle(at, size, t.color(C::Accent).scale_alpha(t.alpha(AlphaRole::Tint)));
                if current == Some(hit) { frame.stroke_rectangle(at, size, Stroke::default().with_width(2.0).with_color(t.color(C::Accent))) }
            }
        }
        vec![frame.into_geometry()]
    }

    fn mouse_interaction(&self, _: &(), bounds: Rectangle, cursor: mouse::Cursor) -> mouse::Interaction {
        if self.link_under(bounds, cursor).is_some() { mouse::Interaction::Pointer } else { mouse::Interaction::default() }
    }
}

#[cfg(test)]
mod tests;
