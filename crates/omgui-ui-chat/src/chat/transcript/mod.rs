mod links;
mod math;
mod prose;
mod rows;
mod selection;

use iced::widget::{self, button, container, markdown, scrollable, sensor, space, stack};
use iced::{Element, Fill, Task};
use omgui_core::{Dom, ElementKind, Node, NodeId, Op, Patch, Role, attr, schema::TEXT};
use omgui_ui_kit::style::{self as kit, ButtonKind};
use omgui_ui_kit::widgets::{Heights, VirtualList, plain};
use omgui_ui_kit::theme::{LayoutRole, SpaceRole as Sp, TextRole as T, generation, sp, text_size as ts, tokens, width};
use prose::Streamed;
use rows::RowCtx;
use std::cell::OnceCell;
use std::collections::{HashMap, HashSet};
use std::ops::Range;

const OVERSCAN: f32 = 600.0;
const DEFAULT_VIEWPORT: f32 = 1000.0;
const ACTIVITY_PAGE_SIZE: usize = 32;
const MAX_WINDOW: usize = 200;
const BOTTOM_SLACK: f32 = 8.0;
const HEIGHT_EPSILON: f32 = 0.5;
const LINE: f32 = 22.0;
const ROW: f32 = 30.0;
const PADDING: f32 = 12.0;
/// Representative body-glyph sample used to convert a configured character count into pixels.
const LINE_CHARS_SAMPLE: &str = "the quick brown fox jumps over the lazy dog 0123456789 ABCDEFGHIJKLMNOPQRSTUVWXYZ";

#[derive(Clone, Copy, Debug, Default, PartialEq)]
pub struct ScrollMetrics {
    pub offset: f32,
    pub viewport: f32,
    pub content: f32,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Message {
    Scrolled(ScrollMetrics),
    Measured { key: NodeId, height: f32 },
    Toggle(NodeId),
    ToggleActivityEntry(NodeId),
    ActivityPage(NodeId, usize),
    Rewind(NodeId),
    OpenMcpApp(NodeId),
    Link(markdown::Uri),
    Copy(String),
    JumpToLatest,
    /// The scrollable was (re)built, so it sits at the top and needs its position back.
    Mounted,
}

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
enum ItemKind { User, Assistant, System, Activity, Decision, Todo, Surface, Compaction, Ext }

#[derive(Clone, Debug, PartialEq)]
struct Item {
    key: NodeId,
    top: NodeId,
    kind: ItemKind,
    entries: Vec<NodeId>,
    mixed: bool,
}

#[derive(Default)]
struct ActivityView {
    summary: OnceCell<rows::ActivitySummary>,
    page: usize,
    individual_folds: bool,
}

impl ActivityView {
    fn range(&self, len: usize) -> Range<usize> {
        let start = self.page.min(len.saturating_sub(1) / ACTIVITY_PAGE_SIZE) * ACTIVITY_PAGE_SIZE;
        start..(start + ACTIVITY_PAGE_SIZE).min(len)
    }
}

#[derive(Clone, Copy, Debug)]
struct Span {
    first: NodeId,
    len: usize,
}

pub struct State {
    session: Option<NodeId>,
    items: Vec<Item>,
    heights: Heights,
    pos: HashMap<NodeId, usize>,
    owner: HashMap<NodeId, NodeId>,
    spans: HashMap<NodeId, Span>,
    measured: HashMap<NodeId, f32>,
    streamed: HashMap<NodeId, OnceCell<Streamed>>,
    activities: HashMap<NodeId, ActivityView>,
    expanded: HashSet<NodeId>,
    expanded_entries: HashSet<NodeId>,
    metrics: ScrollMetrics,
    known: bool,
    follow: bool,
    /// Offset to put back once the rebuilt scrollable reports in; it starts at the top.
    restoring: Option<f32>,
    look: std::cell::Cell<prose::Look>,
    /// Configured transcript line length in characters (`None` = theme default).
    line_length: Option<u16>,
    /// Cached pixel width for `line_length` at the current theme generation.
    width: std::cell::Cell<Option<(u64, f32)>>,
    scroll_id: widget::Id,
}

impl Default for State {
    fn default() -> Self {
        Self {
            session: None,
            items: Vec::new(),
            heights: Heights::default(),
            pos: HashMap::new(),
            owner: HashMap::new(),
            spans: HashMap::new(),
            measured: HashMap::new(),
            streamed: HashMap::new(),
            activities: HashMap::new(),
            expanded: HashSet::new(),
            expanded_entries: HashSet::new(),
            metrics: ScrollMetrics::default(),
            known: false,
            follow: true,
            restoring: None,
            look: prose::Look::new(&tokens()).into(),
            line_length: None,
            width: std::cell::Cell::new(None),
            scroll_id: widget::Id::unique(),
        }
    }
}

impl State {
    pub fn saved_scroll(&self) -> Option<f32> { (!self.follow).then_some(self.metrics.offset) }

    pub fn restore(&mut self, saved: Option<f32>) -> Task<Message> {
        self.restoring = saved;
        match saved {
            Some(offset) => {
                self.follow = false;
                self.metrics.offset = offset;
                self.scroll_to(offset)
            }
            None => {
                // Forget the old offset so a rebuilt scrollable's first report at the top doesn't read as scrolling up.
                (self.follow, self.known) = (true, false);
                widget::operation::snap_to_end(self.scroll_id.clone())
            }
        }
    }

    fn scroll_to(&self, offset: f32) -> Task<Message> {
        widget::operation::scroll_to(self.scroll_id.clone(), widget::operation::AbsoluteOffset { x: None, y: Some(offset) })
    }

    fn look(&self) -> prose::Look {
        let look = self.look.get();
        if look.generation == generation() { return look }
        let look = prose::Look::new(&tokens());
        self.look.set(look);
        look
    }

    /// Applies a configured line length, dropping stale measurements and re-estimating row heights
    /// so virtualization stays consistent with the new wrap width.
    pub fn set_line_length(&mut self, length: Option<u16>, dom: Option<&Dom>) {
        if self.line_length == length { return }
        self.line_length = length;
        self.measured.clear();
        self.width.set(None);
        if let Some(dom) = dom {
            for (index, item) in self.items.iter().enumerate() {
                let height = self.estimate(dom, item);
                self.heights.set(index, height);
            }
        }
    }

    /// Pixel width for the configured line length: a measured representative Body-glyph average
    /// times the character count, refreshed only when the theme generation changes.
    fn line_width(&self) -> Option<f32> {
        let chars = self.line_length?;
        let generation = generation();
        if let Some((_, width)) = self.width.get().filter(|(cached, _)| *cached == generation) {
            return Some(width);
        }
        let avg = omgui_ui_kit::text::measure_text_width(LINE_CHARS_SAMPLE, ts(T::Body), tokens().font(T::Body)) / LINE_CHARS_SAMPLE.len() as f32;
        let width = avg * f32::from(chars);
        self.width.set(Some((generation, width)));
        Some(width)
    }

    pub fn reshown(&mut self) { (self.follow, self.known) = (true, false) }

    pub fn load(&mut self, dom: &Dom) {
        self.items.clear();
        self.heights = Heights::default();
        self.pos.clear();
        self.owner.clear();
        self.spans.clear();
        self.measured.clear();
        self.streamed.clear();
        self.activities.clear();
        self.expanded.clear();
        self.expanded_entries.clear();
        let root = dom.root().filter(|r| r.kind == ElementKind::Session);
        self.session = root.map(|r| r.id);
        let Some(session) = self.session else { return };
        let tops: Vec<NodeId> = dom.children(session).map(|n| n.id).collect();
        for top in tops {
            let at = self.items.len();
            self.rebuild_top(dom, top, at..at);
        }
    }

    pub fn apply(&mut self, patch: &Patch, dom: &Dom) {
        match &patch.op {
            Op::Insert { kind: ElementKind::Session, .. } => self.load(dom),
            Op::Insert { .. } => self.inserted(dom, patch.node),
            Op::Set { name, .. } => self.set(dom, patch.node, name),
            Op::Append { text } => {
                if let (Some(streamed), Some(node)) = (self.streamed.get_mut(&patch.node).and_then(OnceCell::get_mut), dom.get(patch.node)) {
                    streamed.append(&node.text, text);
                }
                self.reestimate(dom, patch.node);
            }
            Op::Remove if Some(patch.node) == self.session => self.load(dom),
            Op::Remove => {
                let top = if self.spans.contains_key(&patch.node) { Some(patch.node) } else { self.owner.get(&patch.node).and_then(|k| self.pos.get(k)).map(|i| self.items[*i].top) };
                if let Some(top) = top {
                    self.restructure(dom, top);
                }
            }
        }
    }

    pub fn update(&mut self, message: Message) -> Task<Message> {
        match message {
            Message::Scrolled(metrics) => self.scrolled(metrics),
            Message::Mounted => self.restore(self.saved_scroll()),
            Message::Measured { key, height } => self.measure(key, height),
            Message::Toggle(key) => {
                if !self.expanded.remove(&key) {
                    self.expanded.insert(key);
                }
                Task::none()
            }
            Message::ActivityPage(key, page) => {
                let Some(&index) = self.pos.get(&key) else { return Task::none() };
                let Some(activity) = self.activities.get_mut(&key) else { return Task::none() };
                activity.page = page;
                self.restore(Some(self.heights.prefix(index) as f32))
            }
            Message::ToggleActivityEntry(key) => {
                if !self.expanded_entries.remove(&key) {
                    self.expanded_entries.insert(key);
                }
                Task::none()
            }
            Message::Rewind(_) | Message::OpenMcpApp(_) | Message::Link(_) => Task::none(),
            Message::Copy(text) => iced::clipboard::write(text),
            Message::JumpToLatest => {
                (self.follow, self.restoring) = (true, None);
                widget::operation::snap_to_end(self.scroll_id.clone())
            }
        }
    }

    fn cx<'a>(&'a self, dom: &'a Dom, item: &Item, parse: bool, rewind: bool, root: Option<&'a std::path::Path>) -> Option<RowCtx<'a>> {
        let node = dom.get(item.key)?;
        let cell = self.streamed.get(&item.key);
        let streamed = if parse { cell.map(|c| c.get_or_init(|| Streamed::new(&node.text))) } else { cell.and_then(OnceCell::get) };
        Some(RowCtx { dom, node, expanded: self.expanded.contains(&item.key), streamed, look: self.look(), rewind, wide: self.line_length.is_some(), chars_per_line: self.line_length.map_or(rows::CHARS_PER_LINE, |n| n as usize), activity: self.activities.get(&item.key), expanded_entries: &self.expanded_entries, root })
    }

    /// Renders the transcript; with a `root`, file references inside it link to the file.
    #[allow(clippy::too_many_arguments)]
    pub fn view<'a, M: 'a>(&'a self, dom: &'a Dom, inset: f32, root: Option<&'a std::path::Path>, rewind: impl Fn(NodeId) -> bool, apps: &[NodeId], map: impl Fn(Message) -> M + Clone + 'a, slot: impl Fn(NodeId) -> Element<'a, M>) -> Element<'a, M> {
        let window = self.window();
        let above = self.heights.prefix(window.start) as f32;
        let below = (self.heights.total() - self.heights.prefix(window.end)) as f32;
        let default_width = width(LayoutRole::ComposerWidth);
        let message_width = self.line_width().unwrap_or(default_width);
        let (keys, children) = self.items[window].iter().map(|item| {
                let key = item.key;
                let content: Element<'a, M> = match self.cx(dom, item, item.kind != ItemKind::Decision, item.kind == ItemKind::User && rewind(key), root) {
                    _ if item.kind == ItemKind::Decision => slot(key),
                    Some(cx) => rows::view(item, &cx, apps).map(map.clone()),
                    None => space().into(),
                };
                let (on_show, on_resize) = (map.clone(), map.clone());
                let max = if matches!(item.kind, ItemKind::Decision | ItemKind::Activity) { default_width } else { message_width };
                let row = container(container(content).width(Fill).max_width(max)).center_x(Fill).padding([PADDING / 2.0, sp(Sp::Gutter)]);
                let row = sensor(row).key(key.0).anticipate(OVERSCAN).on_show(move |size| on_show(Message::Measured { key, height: size.height }))
                    .on_resize(move |size| on_resize(Message::Measured { key, height: size.height }));
                (key.0, Element::from(row))
            }).unzip();
        let list = VirtualList { top: above, bottom: below + inset, keys, children };
        let on_scroll = map.clone();
        let bar = scrollable::Scrollbar::new().width(omgui_ui_kit::widgets::scrollbar_width()).scroller_width(omgui_ui_kit::widgets::scrollbar_width());
        let transcript = scrollable(list).id(self.scroll_id.clone()).direction(scrollable::Direction::Vertical(bar)).width(Fill).height(Fill).style(kit::scrollbar_iced).on_scroll(move |v| {
            on_scroll(Message::Scrolled(ScrollMetrics { offset: v.absolute_offset().y, viewport: v.bounds().height, content: v.content_bounds().height }))
        });
        // A rebuilt scrollable starts at the top whatever rebuilt it; the sensor reports each mount before it draws.
        let on_mount = map.clone();
        let transcript = sensor(transcript).key(0u64).on_show(move |_| on_mount(Message::Mounted));
        let root = stack![transcript];
        if self.follow {
            return root.into();
        }
        let jump = button(plain("Jump to latest ↓", T::Label)).style(kit::button(ButtonKind::Primary)).padding(kit::button_padding(ButtonKind::Primary, [sp(Sp::S), sp(Sp::L)])).on_press(Message::JumpToLatest);
        let pad = iced::Padding { bottom: sp(Sp::L) + inset, ..iced::Padding::new(sp(Sp::L)) };
        root.push(container(Element::from(jump).map(map)).padding(pad).center_x(Fill).align_bottom(Fill)).into()
    }

    fn window(&self) -> Range<usize> {
        let n = self.items.len();
        let viewport = Some(self.metrics.viewport).filter(|v| self.known && *v > 0.0).unwrap_or(DEFAULT_VIEWPORT) as f64;
        let bottom = (self.heights.total() - viewport).max(0.0);
        let top = if self.follow { bottom } else { f64::from(self.metrics.offset).clamp(0.0, bottom) };
        let range = self.heights.window(top, viewport, f64::from(OVERSCAN));
        if self.follow && range.end == n { n - (n - range.start).min(MAX_WINDOW)..n } else { range.start..range.end.min(range.start + MAX_WINDOW) }
    }

    fn scrolled(&mut self, metrics: ScrollMetrics) -> Task<Message> {
        if let Some(saved) = self.restoring {
            let target = saved.min((metrics.content - metrics.viewport).max(0.0));
            if (metrics.offset - target).abs() > HEIGHT_EPSILON {
                (self.metrics, self.known) = (ScrollMetrics { offset: target, ..metrics }, true);
                return self.scroll_to(target);
            }
            self.restoring = None;
        }
        let at_bottom = metrics.offset + metrics.viewport >= metrics.content - BOTTOM_SLACK;
        if at_bottom {
            self.follow = true;
        } else if self.known && metrics.offset + HEIGHT_EPSILON < self.metrics.offset {
            self.follow = false;
        }
        (self.metrics, self.known) = (metrics, true);
        if self.follow && !at_bottom { widget::operation::snap_to_end(self.scroll_id.clone()) } else { Task::none() }
    }

    fn measure(&mut self, key: NodeId, height: f32) -> Task<Message> {
        let Some((index, old)) = self.pos.get(&key).and_then(|&i| Some((i, self.heights.get(i)?))) else { return Task::none() };
        self.measured.insert(key, height);
        let delta = height - old;
        if delta.abs() < HEIGHT_EPSILON {
            return Task::none();
        }
        let above_viewport = self.heights.prefix(index + 1) <= f64::from(self.metrics.offset);
        self.heights.set(index, height);
        if self.follow || !above_viewport {
            return Task::none();
        }
        self.metrics.offset += delta;
        if let Some(saved) = self.restoring.as_mut() { *saved += delta }
        self.metrics.content += delta;
        widget::operation::scroll_by(self.scroll_id.clone(), widget::operation::AbsoluteOffset { x: 0.0, y: delta })
    }

    fn inserted(&mut self, dom: &Dom, id: NodeId) {
        let Some(node) = dom.get(id) else { return };
        if matches!(node.kind, ElementKind::Input | ElementKind::Result | ElementKind::Usage)
            && dom.get(node.parent).is_some_and(|parent| parent.kind == ElementKind::Call)
            && let Some(&key) = self.owner.get(&node.parent)
        {
            if node.kind == ElementKind::Result && let Some(activity) = self.activities.get_mut(&key) {
                activity.summary.take();
            }
            self.owner.insert(id, key);
            self.reestimate(dom, id);
            return;
        }
        let Some(top) = top_of(dom, id) else { return };
        if self.appends_at_end(dom, id, top) { self.append_rows(dom, id, top) } else { self.restructure(dom, top) }
    }

    fn appends_at_end(&self, dom: &Dom, id: NodeId, top: NodeId) -> bool {
        let mut child = id;
        while child != top {
            let Some(parent) = dom.get(child).and_then(|n| dom.get(n.parent)) else { return false };
            if parent.children.last() != Some(&child) {
                return false;
            }
            child = parent.id;
        }
        match self.items.last() {
            None => true,
            Some(last) if last.top == top => true,
            Some(_) if self.spans.contains_key(&top) => false,
            Some(_) => {
                let Some(siblings) = self.session.and_then(|s| dom.get(s)).map(|s| &s.children) else { return false };
                siblings.iter().rev().take_while(|s| **s != top).all(|s| !self.spans.contains_key(s))
            }
        }
    }

    fn emit(&mut self, dom: &Dom, top: NodeId, node: NodeId, out: &mut Vec<Item>) {
        let Some(node) = dom.get(node) else { return };
        let kind = match node.kind {
            ElementKind::Turn => return dom.children(node.id).for_each(|child| self.emit(dom, top, child.id, out)),
            ElementKind::Call | ElementKind::Job => return self.emit_activity(dom, top, node, out),
            // Thoughts join the surrounding tool calls, so a run between two messages folds as one row.
            ElementKind::Message if node.is_thinking() => return self.emit_activity(dom, top, node, out),
            ElementKind::Message => match node.str_attr(attr::ROLE).and_then(Role::parse) {
                Some(Role::User) => ItemKind::User,
                Some(Role::System) => ItemKind::System,
                _ => ItemKind::Assistant,
            },
            ElementKind::Decision => ItemKind::Decision,
            ElementKind::Todo => ItemKind::Todo,
            ElementKind::Surface => ItemKind::Surface,
            ElementKind::Compaction => ItemKind::Compaction,
            ElementKind::Ext if !is_suppressed_ext(node) => ItemKind::Ext,
            _ => return,
        };
        out.push(Item { key: node.id, top, kind, entries: Vec::new(), mixed: false });
        self.owner.insert(node.id, node.id);
        dom.children(node.id).for_each(|child| self.emit(dom, top, child.id, out));
    }

    fn emit_activity(&mut self, dom: &Dom, top: NodeId, node: &Node, out: &mut Vec<Item>) {
        let key = match out.last_mut() {
            Some(last) if last.kind == ItemKind::Activity && last.top == top => {
                last.mixed |= dom.get(last.key).is_some_and(|first| rows::different_activity(first, node));
                last.entries.push(node.id);
                last.key
            }
            _ => {
                out.push(Item { key: node.id, top, kind: ItemKind::Activity, entries: vec![node.id], mixed: false });
                node.id
            }
        };
        self.owner.insert(node.id, key);
        for child in dom.children(node.id) {
            match child.kind {
                ElementKind::Input | ElementKind::Result | ElementKind::Usage if node.kind == ElementKind::Call => dom.descendants(child.id).for_each(|part| { self.owner.insert(part.id, key); }),
                _ => self.emit(dom, top, child.id, out),
            }
        }
    }

    fn append_rows(&mut self, dom: &Dom, id: NodeId, top: NodeId) {
        let start = self.items.len();
        let last_entries = self.items.last().map_or(0, |last| last.entries.len());
        let was_mixed = self.items.last().is_some_and(|last| last.mixed);
        let mut items = std::mem::take(&mut self.items);
        self.emit(dom, top, id, &mut items);
        self.items = items;
        if start > 0 && self.items[start - 1].entries.len() != last_entries {
            let item = &self.items[start - 1];
            let activity = self.activities.get_mut(&item.key).unwrap();
            activity.summary.take();
            if self.expanded.contains(&item.key) && !was_mixed && !activity.individual_folds && item.mixed {
                self.expanded_entries.extend(item.entries[activity.range(last_entries)].iter().copied());
            }
            self.reestimate(dom, item.key);
        }
        for index in start..self.items.len() {
            self.prepare_row(index);
            self.heights.push(self.height_of(dom, &self.items[index]));
            self.pos.insert(self.items[index].key, index);
        }
        let added = self.items.len() - start;
        if added > 0 {
            let first = self.items[start].key;
            self.spans.entry(top).and_modify(|span| span.len += added).or_insert(Span { first, len: added });
        }
    }

    fn restructure(&mut self, dom: &Dom, top: NodeId) {
        let range = self.span_range(top).unwrap_or_else(|| {
            let siblings = self.session.and_then(|s| dom.get(s)).map_or(&[][..], |s| &s.children);
            let at = siblings.iter().rev().skip_while(|s| **s != top).skip(1).find_map(|s| self.span_range(*s)).map_or(0, |r| r.end);
            at..at
        });
        self.rebuild_top(dom, top, range);
    }

    fn span_range(&self, top: NodeId) -> Option<Range<usize>> {
        let span = self.spans.get(&top)?;
        let start = *self.pos.get(&span.first)?;
        Some(start..start + span.len)
    }

    fn rebuild_top(&mut self, dom: &Dom, top: NodeId, range: Range<usize>) {
        let mut fresh = Vec::new();
        self.emit(dom, top, top, &mut fresh);
        let kept: HashSet<NodeId> = fresh.iter().map(|r| r.key).collect();
        let mut visible = HashSet::new();
        for old in &self.items[range.clone()] {
            if let Some(activity) = self.activities.get(&old.key)
                && self.expanded.contains(&old.key)
            {
                visible.extend(old.entries[activity.range(old.entries.len())].iter().copied().filter(|id| {
                    !(old.mixed || activity.individual_folds) || self.expanded_entries.contains(id)
                }));
            }
            for id in &old.entries {
                if !dom.contains(*id) {
                    self.expanded_entries.remove(id);
                }
            }
            if !kept.contains(&old.key) {
                self.activities.remove(&old.key);
                self.pos.remove(&old.key);
                self.measured.remove(&old.key);
                self.streamed.remove(&old.key);
                self.expanded.remove(&old.key);
            }
        }
        for item in fresh.iter().filter(|item| item.kind == ItemKind::Activity) {
            let old = self.pos.get(&item.key).map(|&i| &self.items[i]);
            if old.is_some_and(|old| old.entries == item.entries && old.mixed == item.mixed) { continue }
            let Some(index) = item.entries.iter().position(|id| visible.contains(id)) else {
                if !item.mixed { self.expanded.remove(&item.key); }
                else if self.expanded.contains(&item.key) {
                    for id in &item.entries { self.expanded_entries.remove(id); }
                }
                continue;
            };
            let activity = self.activities.entry(item.key).or_default();
            activity.page = index / ACTIVITY_PAGE_SIZE;
            self.expanded.insert(item.key);
            activity.individual_folds = !item.mixed && item.entries.iter().any(|id| !visible.contains(id));
            for id in &item.entries {
                if visible.contains(id) { self.expanded_entries.insert(*id); }
                else { self.expanded_entries.remove(id); }
            }
        }
        let (start, added) = (range.start, fresh.len());
        self.items.splice(range.clone(), fresh);
        (start..start + added).for_each(|index| self.prepare_row(index));
        let heights: Vec<f32> = self.items[start..start + added].iter().map(|r| self.height_of(dom, r)).collect();
        self.heights.splice(range, heights);
        for (index, row) in self.items.iter().enumerate().skip(start) {
            self.pos.insert(row.key, index);
        }
        match self.items.get(start).filter(|_| added > 0) {
            Some(first) => self.spans.insert(top, Span { first: first.key, len: added }),
            None => self.spans.remove(&top),
        };
    }

    fn prepare_row(&mut self, index: usize) {
        let row = &self.items[index];
        if row.kind == ItemKind::Activity {
            self.activities.entry(row.key).or_default().summary.take();
        }
        if row.kind == ItemKind::Assistant {
            self.streamed.entry(row.key).or_default();
        } else {
            self.streamed.remove(&row.key);
        }
    }

    fn set(&mut self, dom: &Dom, id: NodeId, name: &str) {
        let Some(node) = dom.get(id) else { return };
        if node.kind == ElementKind::Session && name == attr::HARNESS {
            for activity in self.activities.values_mut() { activity.summary.take(); }
        }
        if matches!((node.kind, name),
            (ElementKind::Call | ElementKind::Job, attr::STATUS | attr::STARTED | attr::ENDED | attr::TOOL | attr::TITLE | attr::CALL_ID | attr::CALL | attr::KIND | attr::ID)
            | (ElementKind::Result, attr::IS_ERROR) | (ElementKind::Message, attr::STATUS))
            && let Some(key) = self.owner.get(&id)
            && let Some(activity) = self.activities.get_mut(key)
        {
            activity.summary.take();
            if node.kind == ElementKind::Call && name == attr::TOOL {
                let item = &mut self.items[self.pos[key]];
                let first = dom.get(item.key).unwrap();
                let mixed = item.entries.iter().skip(1).filter_map(|id| dom.get(*id)).any(|node| rows::different_activity(first, node));
                if mixed && !item.mixed && !activity.individual_folds && self.expanded.contains(key) {
                    self.expanded_entries.extend(item.entries[activity.range(item.entries.len())].iter().copied());
                }
                if item.mixed && !mixed {
                    activity.individual_folds = item.entries.iter().any(|id| !self.expanded_entries.contains(id));
                }
                item.mixed = mixed;
            }
        }
        if matches!((node.kind, name), (ElementKind::Message, attr::ROLE | attr::KIND)) {
            if let Some(top) = top_of(dom, id) {
                self.restructure(dom, top);
            }
        } else if name == TEXT {
            if let Some(cell) = self.streamed.get_mut(&id) {
                cell.take();
            }
            self.reestimate(dom, id);
        }
    }

    fn reestimate(&mut self, dom: &Dom, id: NodeId) {
        let Some(key) = self.owner.get(&id).copied().filter(|k| !self.measured.contains_key(k)) else { return };
        let Some(&index) = self.pos.get(&key) else { return };
        let estimate = self.estimate(dom, &self.items[index]);
        self.heights.set(index, estimate);
    }

    fn height_of(&self, dom: &Dom, row: &Item) -> f32 { self.measured.get(&row.key).copied().unwrap_or_else(|| self.estimate(dom, row)) }
    fn estimate(&self, dom: &Dom, row: &Item) -> f32 { self.cx(dom, row, false, false, None).map_or(ROW, |cx| rows::estimate(row, &cx)) + PADDING }
}

/// The file behind a transcript file link: `None` when `uri` is not one, an
/// error when its file is gone or now resolves outside the session folder.
pub fn file_link(uri: &str) -> Option<Result<omgui_ui_session::hooks::FileRef, String>> {
    links::file(uri)
}

/// A model-written link naming a local file explicitly (`file://` or an absolute path), wherever it is.
pub fn explicit_file(uri: &str) -> Option<omgui_ui_session::hooks::FileRef> {
    links::explicit_file(uri)
}

/// omp ext types that render as-is: live RPC notices the user needs to see.
const OMP_SHOWN_EXT: &[&str] = &["command_output", "notice", "open_url", "prompt_error"];

fn is_suppressed_ext(node: &Node) -> bool {
    let kind = node.str_attr(attr::TYPE);
    if kind == Some(omgui_ui_session::sessions::COMMANDS_EXT) { return true }
    if node.str_attr(attr::HARNESS) == Some("opencode") && kind == Some("prompt-context") { return true }
    node.str_attr(attr::HARNESS) == Some("omp") && !kind.is_some_and(|k| OMP_SHOWN_EXT.contains(&k)) && ext_summary(node).is_none()
}

/// One readable line for omp import entries whose raw JSON carries user-facing content; None hides the row.
fn ext_summary(node: &Node) -> Option<String> {
    if node.str_attr(attr::HARNESS) != Some("omp") { return None }
    let kind = node.str_attr(attr::TYPE)?;
    let raw = if node.text.is_empty() { node.str_attr(attr::RAW).unwrap_or_default() } else { node.text.as_str() };
    let json: serde_json::Value = serde_json::from_str(raw).ok()?;
    let text = |v: &serde_json::Value| match v {
        serde_json::Value::String(s) => Some(s.clone()),
        serde_json::Value::Array(parts) => Some(parts.iter().filter_map(|p| p.as_str().or_else(|| p.get("text").and_then(serde_json::Value::as_str))).collect::<Vec<_>>().join(" ")),
        _ => None,
    };
    let summary = match kind {
        "branch_summary" => json.get("summary").and_then(text),
        "custom_message" => json.get("content").and_then(text),
        k if k.starts_with("message:") => json.get("message").and_then(|m| m.get("content")).and_then(text),
        "ttsr_injection" => json.get("injectedRules").and_then(serde_json::Value::as_array).map(|rules| rules.iter().filter_map(|r| r.as_str().or_else(|| r.get("name").and_then(serde_json::Value::as_str))).collect::<Vec<_>>().join(", ")).filter(|r| !r.is_empty()).map(|r| format!("Rules injected: {r}")),
        "custom:goal-completed" => {
            let data = json.get("data");
            let detail = ["summary", "message", "goal", "objective", "title"].iter().find_map(|f| data.and_then(|d| d.get(*f)).and_then(serde_json::Value::as_str));
            Some(detail.map_or_else(|| "Goal completed".to_owned(), |d| format!("Goal completed: {d}")))
        }
        _ => None,
    }?;
    let line = summary.lines().map(str::trim).find(|l| !l.is_empty())?;
    Some(line.to_owned())
}

fn top_of(dom: &Dom, id: NodeId) -> Option<NodeId> {
    let mut top = dom.get(id).filter(|n| n.kind != ElementKind::Session)?;
    for ancestor in dom.ancestors(id) {
        if ancestor.kind == ElementKind::Session {
            return Some(top.id);
        }
        top = ancestor;
    }
    None
}

#[cfg(test)]
#[path = "../../../tests/unit/transcript_activity.rs"]
mod activity_tests;

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn following_session_snaps_to_end_on_restore() {
        let mut state = State::default();
        let task = state.restore(None);
        assert!(state.follow);
        assert_eq!(state.saved_scroll(), None);
        assert!(iced_runtime::task::into_stream(task).is_some(), "following sessions snap to end");
    }

    #[test]
    fn a_remount_from_any_cause_puts_the_position_back() {
        let metrics = |offset| Message::Scrolled(ScrollMetrics { offset, viewport: 600.0, content: 1000.0 });
        let mut state = State::default();
        let _ = state.update(metrics(400.0));
        let _ = state.update(metrics(120.0));
        let _ = state.update(Message::Mounted);
        let task = state.update(metrics(0.0));
        assert!(iced_runtime::task::into_stream(task).is_some(), "the rebuilt scrollable is scrolled back");
        assert_eq!(state.saved_scroll(), Some(120.0));
        let _ = state.update(metrics(120.0));
        let _ = state.update(metrics(0.0));
        assert_eq!(state.saved_scroll(), Some(0.0), "a genuine scroll to the top after the restore sticks");

        let mut following = State::default();
        let _ = following.update(metrics(400.0));
        let _ = following.update(Message::Mounted);
        let _ = following.update(metrics(0.0));
        assert_eq!(following.saved_scroll(), None, "a following transcript keeps following through a remount");
    }

    fn transcript_dom(user: &str, assistant: &str, system: Option<&str>) -> Dom {
        use omgui_core::{DomWriter, MemorySink, TurnStatus, Value};
        let sink = MemorySink::new();
        let w = DomWriter::new(&sink);
        let root = w.insert(NodeId::DOCUMENT, ElementKind::Session, [
            (attr::ID, Value::from("reading-width")),
            (attr::HARNESS, "test".into()),
            (attr::NODE, "test".into()),
            (attr::CREATED, 1i64.into()),
        ], "").unwrap();
        let turn = w.insert(root, ElementKind::Turn, [(attr::STATUS, TurnStatus::Done.as_str())], "").unwrap();
        w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::User.as_str())], user).unwrap();
        w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::Assistant.as_str())], assistant).unwrap();
        if let Some(system) = system {
            w.insert(turn, ElementKind::Message, [(attr::ROLE, Role::System.as_str())], system).unwrap();
        }
        sink.dom()
    }

    #[test]
    fn system_rows_wrap_at_configured_line_length_and_viewport() {
        use iced::Size;
        fn text_width(text: &str, ui: &mut iced_test::Simulator<'_, Message>) -> f32 {
            ui.find(|candidate: iced_test::selector::Candidate<'_>| match candidate {
                iced_test::selector::Candidate::Text { bounds, content, .. } if content == text => Some(bounds.width),
                _ => None,
            }).unwrap()
        }
        fn render(text: &str, state: &State, dom: &Dom, size: Size) -> f32 {
            let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), size, state.view(dom, 0.0, None, |_| false, &[], |m| m, |_| space().into()));
            text_width(text, &mut ui)
        }
        let text = "the quick brown fox jumps over the lazy dog".repeat(20);
        let dom = transcript_dom("", "", Some(&text));
        let mut state = State::default();
        state.load(&dom);
        let default = render(&text, &state, &dom, Size::new(1200.0, 800.0));
        state.set_line_length(Some(40), Some(&dom));
        let forty = render(&text, &state, &dom, Size::new(1200.0, 800.0));
        state.set_line_length(Some(80), Some(&dom));
        let eighty = render(&text, &state, &dom, Size::new(1200.0, 800.0));
        state.set_line_length(Some(200), Some(&dom));
        let two_hundred = render(&text, &state, &dom, Size::new(1200.0, 800.0));
        assert!(forty < eighty && eighty < two_hundred, "wider settings wrap later: {forty} < {eighty} < {two_hundred}");
        assert!(forty < default, "a configured line length narrows the theme default: {forty} vs {default}");
        assert!(two_hundred > default, "a configured width replaces the composer cap: {two_hundred} vs {default}");
        state.set_line_length(None, Some(&dom));
        let fit_default = render(&text, &state, &dom, Size::new(360.0, 600.0));
        state.set_line_length(Some(40), Some(&dom));
        let fit_forty = render(&text, &state, &dom, Size::new(360.0, 600.0));
        state.set_line_length(Some(200), Some(&dom));
        let fit_two_hundred = render(&text, &state, &dom, Size::new(360.0, 600.0));
        assert!(fit_forty <= fit_default, "a narrow viewport still bounds the 40-char width: {fit_forty} vs {fit_default}");
        assert_eq!(fit_two_hundred, fit_default, "the viewport, not the setting, bounds very wide settings");
        assert!(fit_default <= 360.0, "nothing exceeds the viewport: {fit_default}");
    }

    #[test]
    fn configured_width_wraps_user_and_assistant_rows_taller() {
        use iced::{Event, Size};
        use std::collections::HashMap;
        let user = "Please think carefully about the following request and provide a detailed answer covering every single point raised here ".repeat(8);
        let assistant = "Here is a very thorough response that keeps going on and on across many long words and clauses without stopping until it reaches the end of the paragraph ".repeat(8);
        let dom = transcript_dom(&user, &assistant, None);
        let mut state = State::default();
        state.load(&dom);
        let user_key = state.items.iter().find(|i| i.kind == ItemKind::User).unwrap().key;
        let assistant_key = state.items.iter().find(|i| i.kind == ItemKind::Assistant).unwrap().key;
        let measured = |state: &State, size: Size| {
            let mut ui = iced_test::Simulator::with_size(iced::Settings::default(), size, state.view(&dom, 0.0, None, |_| false, &[], |m| m, |_| space().into()));
            let redraw = Event::Window(iced::window::Event::RedrawRequested(std::time::Instant::now()));
            for _ in 0..6 { let _ = ui.simulate([redraw.clone()]); }
            let mut heights: HashMap<NodeId, f32> = HashMap::new();
            for message in ui.into_messages() {
                if let Message::Measured { key, height } = message {
                    heights.insert(key, height);
                }
            }
            assert!(heights.contains_key(&user_key) && heights.contains_key(&assistant_key), "sensors measured both rows: {heights:?}");
            heights
        };
        let base = measured(&state, Size::new(1200.0, 800.0));
        state.set_line_length(Some(40), Some(&dom));
        let capped = measured(&state, Size::new(1200.0, 800.0));
        assert!(capped[&user_key] > base[&user_key], "user wraps taller under a configured line length: {} vs {}", capped[&user_key], base[&user_key]);
        assert!(capped[&assistant_key] > base[&assistant_key], "assistant wraps taller under a configured line length: {} vs {}", capped[&assistant_key], base[&assistant_key]);
        // A viewport narrower than every cap makes the setting irrelevant: identical heights.
        state.set_line_length(None, Some(&dom));
        let tight_base = measured(&state, Size::new(250.0, 600.0));
        state.set_line_length(Some(40), Some(&dom));
        let tight_capped = measured(&state, Size::new(250.0, 600.0));
        assert_eq!(tight_base[&user_key], tight_capped[&user_key]);
        assert_eq!(tight_base[&assistant_key], tight_capped[&assistant_key]);
    }

    #[test]
    fn estimates_track_configured_chars_per_line_and_invalidate_reestimates() {
        let user = "A somewhat long user message that will wrap onto several lines under a tighter line length setting ".repeat(4);
        let assistant = "An even longer assistant reply whose wrapping determines the estimate for the row ".repeat(6);
        let dom = transcript_dom(&user, &assistant, None);
        let mut state = State::default();
        state.load(&dom);
        let before: Vec<f32> = (0..state.heights.len()).map(|i| state.heights.get(i).unwrap()).collect();
        let user_index = state.items.iter().position(|i| i.kind == ItemKind::User).unwrap();
        let assistant_index = state.items.iter().position(|i| i.kind == ItemKind::Assistant).unwrap();
        let _ = state.measure(state.items[user_index].key, 100.0);
        state.set_line_length(Some(40), Some(&dom));
        assert!(state.measured.is_empty(), "width changes drop stale measurements");
        assert!(state.heights.get(user_index).unwrap() > before[user_index], "user estimate grows under a narrower line length");
        assert!(state.heights.get(assistant_index).unwrap() > before[assistant_index], "assistant estimate grows under a narrower line length");
        state.set_line_length(None, Some(&dom));
        assert_eq!((0..state.heights.len()).map(|i| state.heights.get(i).unwrap()).collect::<Vec<_>>(), before, "theme default restores original estimates");
    }

    #[test]
    fn omp_bookkeeping_ext_is_hidden_and_custom_messages_read_as_summaries() {
        use omgui_core::{Draft, Value};
        let mut dom = Dom::new();
        let mut insert = |parent, kind, attrs: Vec<(&'static str, Value)>, text: &str| dom.commit(Draft::insert(parent, kind, attrs, text), 0).unwrap().node;
        let session = insert(NodeId::DOCUMENT, ElementKind::Session, vec![(attr::ID, "s".into()), (attr::HARNESS, "omp".into()), (attr::NODE, "local".into()), (attr::CREATED, 0i64.into())], "");
        let turn = insert(session, ElementKind::Turn, Vec::new(), "");
        let ext = |kind: &str| vec![(attr::HARNESS, Value::from("omp")), (attr::TYPE, Value::from(kind))];
        let hidden: Vec<NodeId> = ["custom:tool_execution_start", "custom:system-prompt-digest", "custom:session_exit", "custom:todo_hud_state", "session_init", "model_usage", "credential_pin", "title", "service_tier_change", "reset_boundary", "some_future_entry"]
            .into_iter().map(|kind| insert(turn, ElementKind::Ext, ext(kind), r#"{"type":"custom","data":{"x":1}}"#)).collect();
        let message = insert(turn, ElementKind::Ext, ext("custom_message"), r#"{"type":"custom_message","customType":"note","content":[{"type":"text","text":"\nRemember the tests"}]}"#);
        let empty_rules = insert(turn, ElementKind::Ext, ext("ttsr_injection"), r#"{"type":"ttsr_injection","injectedRules":[]}"#);
        let notice = insert(turn, ElementKind::Ext, ext("notice"), r#"{"message":"hi"}"#);
        let mut state = State::default();
        state.load(&dom);
        assert_eq!(state.items.iter().map(|item| item.key).collect::<Vec<_>>(), [message, notice]);
        assert!(hidden.iter().chain([&empty_rules]).all(|id| dom.get(*id).is_some()), "suppressed ext nodes stay in the DOM");
        assert_eq!(ext_summary(dom.get(message).unwrap()).as_deref(), Some("Remember the tests"));
    }
}
