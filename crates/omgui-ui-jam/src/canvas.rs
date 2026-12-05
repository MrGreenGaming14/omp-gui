use std::collections::{BTreeMap, HashMap};
use std::time::{Duration, Instant};

use iced::widget::{container, responsive, row, stack};
use iced::widget::canvas::{self, Frame, LineDash, Path, Stroke};
use iced::{Alignment, Element, Event, Fill, Point, Rectangle, Renderer, Size, Theme, Vector, mouse};
use omgui_jam::graph::{Graph, Node, NodeKind};
use omgui_jam::run::{NodeState, Run};
use omgui_ui_kit::{motion, style::{self, ButtonKind as B, Surface}, widgets as w};
use omgui_ui_kit::text::{EllipsisMode, ellipsize_text, measure_text_width};
use omgui_ui_kit::theme::{AlphaRole, ColorRole as C, RadiusRole, SpaceRole as S, TextRole as T, TokenSet, for_theme, sp, tokens};

use super::{editor::Edit, graph::{Msg, Zoom, message}, runs::{self, RunUi}};

pub(crate) type Positions = BTreeMap<String, (f32, f32)>;

/// Scale factor per wheel notch; trackpads report pixels, folded into notches of this many pixels.
const ZOOM_STEP: f32 = 1.1;
const WHEEL_PIXELS: f32 = 40.0;

pub(crate) fn view<'a>(run: &'a Run, ui: &'a RunUi) -> Element<'a, Msg> {
    responsive(move |size| {
        let metrics = Metrics::new(&tokens());
        let mut scene = Scene::default();
        let graph = ui.editor.graph(run.loaded.top());
        scene.scope(run, ui, graph, "", Point::ORIGIN, &metrics, None);
        let selected = ui.editor.selected_id(graph);
        let canvas = Canvas { scene, ui, metrics, selected, movable: runs::active(&run.status) };
        let scale = canvas.transform(size).scale;
        let plane = canvas::Canvas::new(canvas).width(Fill).height(Fill);
        let controls = row![
            zoom("Fit", Zoom::Fit), zoom("100%", Zoom::Actual),
            zoom("−", Zoom::Scale(scale / 1.25)), zoom("+", Zoom::Scale(scale * 1.25)),
        ];
        let corner = container(container(controls).style(style::container(Surface::Raised)).padding(sp(S::Xs) / 2.0))
            .width(Fill).height(Fill).padding(sp(S::S)).align_x(Alignment::End).align_y(Alignment::End);
        stack![container(plane).id("jam.graph.canvas"), corner].into()
    }).into()
}

fn zoom(label: &str, value: Zoom) -> Element<'_, Msg> { w::text_button(label, B::Ghost, Some(Msg::Zoom(value))).into() }

struct Metrics { size: Size, step: Size, pad: f32 }

impl Metrics {
    fn new(t: &TokenSet) -> Self {
        let large = t.space(S::Xl);
        let size = Size::new(large * 3.9, large * 1.35);
        Self { size, step: Size::new(size.width + large * 1.15, size.height + large * 1.12), pad: t.space(S::S) }
    }
}

#[derive(Default)]
struct Scene<'a> { nodes: Vec<BoxNode<'a>>, links: Vec<Line<'a>> }

struct BoxNode<'a> {
    node: &'a Node,
    id: String,
    title: String,
    caption: std::borrow::Cow<'a, str>,
    visit: Option<String>,
    state: NodeState,
    kind: Draft,
    invalid: bool,
    grouped: bool,
    parent: Option<usize>,
    top: bool,
    rect: Rectangle,
}

#[derive(Clone, Copy, PartialEq)]
enum Draft { Saved, New, Deleted }

struct Line<'a> { from: usize, to: usize, edge: Option<usize>, outcome: &'a str, limit: Option<u32>, lane: u32, invalid: bool }

impl<'a> Scene<'a> {
    fn scope(&mut self, run: &'a Run, ui: &'a RunUi, graph: &'a Graph, scope: &str, origin: Point, m: &Metrics, placements: Option<&Positions>) {
        let top = scope.is_empty();
        let mut indices = HashMap::with_capacity(graph.nodes.len());
        let saved = run.loaded.top();
        let deleted = top && ui.editor.editing();
        let shown = graph.nodes.iter().map(|n| {
            let new = deleted && !saved.nodes.iter().any(|old| old.id == n.id);
            (n, if new { Draft::New } else { Draft::Saved })
        }).chain(saved.nodes.iter().filter(|n| deleted && !graph.nodes.iter().any(|draft| draft.id == n.id)).map(|n| (n, Draft::Deleted)));
        let build = |x, y| Rectangle::new(origin + Vector::new(x * m.step.width, y * m.step.height), m.size);
        let mut next_row = 0.0f32;
        for (node, draft) in shown {
            let position = if top { ui.position(&node.id) }
                else { placements.and_then(|p| p.get(&node.id)).copied().unwrap_or_default() };
            next_row = next_row.max(position.1 + 1.0);
            let rect = build(position.0, position.1);
            let id = runs::qualify(scope, &node.id);
            let (data, progress) = ui.progress(run, &id);
            let state = runs::node_state(run, data);
            let icon = match &node.kind { NodeKind::Agent(_) => "♙", NodeKind::Program(_) => "›_", NodeKind::Graph { .. } => "◇" };
            let title = if let Some(p) = progress.filter(|p| p.workers != 0) { format!("{icon} {}[×{}]", node.id, p.workers) }
                else { format!("{icon} {}{}", node.id, if matches!(&node.kind, NodeKind::Graph { .. }) { " ▸" } else { "" }) };
            let visit = data.zip(runs::limit(graph, &node.id)).map(|(d, max)| format!("visit {}/{max}", d.visit));
            let caption = runs::caption(run, node, data, progress);
            let index = self.nodes.len();
            indices.insert(node.id.as_str(), index);
            let invalid = top && ui.errors.iter().any(|error| error.node.as_deref() == Some(node.id.as_str()));
            self.nodes.push(BoxNode { node, id, title, caption, visit, state, kind: draft, invalid, grouped: false, parent: None, top, rect });
        }
        let mut lanes = HashMap::<_, u32>::new();
        let mut connect = |from: usize, to: usize, edge, outcome, limit, invalid| {
            let lane = lanes.entry((from, to)).or_default();
            self.links.push(Line { from, to, edge, outcome, limit, lane: *lane, invalid });
            *lane += 1;
        };
        for (i, edge) in graph.edges.iter().enumerate() {
            let Some((&from, &to)) = indices.get(edge.from.as_str()).zip(indices.get(edge.to.as_str())) else { continue };
            let invalid = edge.on.is_empty() || (top && ui.errors.iter().any(|error| {
                error.edge.as_ref().is_some_and(|(from, on, to)| from == &edge.from && on == &edge.on && to == &edge.to)
            }));
            connect(from, to, top.then_some(i), &edge.on, edge.max_visits, invalid);
        }
        for node in &graph.nodes {
            for dep in &node.after {
                if graph.edges.iter().any(|edge| &edge.from == dep && edge.to == node.id) { continue; }
                if let Some(&from) = indices.get(dep.as_str()) {
                    connect(from, indices[node.id.as_str()], None, "after", None, false);
                }
            }
        }
        // Reserve the rows below this layer for expanded child scopes.
        let mut group_y = origin.y + m.step.height * next_row;
        for node in &graph.nodes {
            let index = indices[node.id.as_str()];
            let current = &self.nodes[index];
            if !ui.expanded.contains(&current.id) { continue; }
            let NodeKind::Graph { graph: name, .. } = &node.kind else { continue };
            let Some(child) = run.loaded.graphs.get(name) else { continue };
            let scope = ui.progress(run, &current.id).0.map_or_else(|| current.id.clone(), |row| row.path.clone());
            let x = current.rect.x - m.pad;
            let start = self.nodes.len();
            let child_origin = Point::new(x + m.pad, group_y + m.size.height + m.pad);
            let positions = ui.children.get(&current.id);
            self.scope(run, ui, child, &scope, child_origin, m, positions);
            let (right, bottom) = self.nodes[start..].iter().fold((x + m.size.width, child_origin.y), |(right, bottom), node| {
                (right.max(node.rect.x + node.rect.width), bottom.max(node.rect.y + node.rect.height))
            });
            for node in &mut self.nodes[start..] { if node.parent.is_none() { node.parent = Some(index); } }
            let group = &mut self.nodes[index];
            group.rect = Rectangle::new(Point::new(x, group_y), Size::new(right - x + m.pad, bottom - group_y + m.pad));
            group.grouped = true;
            group.title = format!("◇ {}  {name}  ▾", node.id);
            group_y = bottom + m.step.height;
        }
    }
}

struct Canvas<'a> { scene: Scene<'a>, ui: &'a RunUi, metrics: Metrics, selected: Option<&'a str>, movable: bool }

#[derive(Default)]
struct Gesture { drag: Option<Drag>, animation: Option<(Instant, f32)> }

struct Drag { hit: Hit, start: Point, delta: Vector }

#[derive(Clone, PartialEq)]
enum Hit { Node(String), Edge(usize), Space }

#[derive(Clone, Copy, Debug, PartialEq)]
struct Transform { origin: Point, scale: f32 }

impl Transform {
    /// Scales by `steps` wheel notches around `at`, keeping the graph point under it fixed. `None` at a scale limit.
    fn zoomed(self, at: Point, steps: f32) -> Option<Self> {
        let scale = (self.scale * ZOOM_STEP.powf(steps)).clamp(runs::MIN_SCALE, runs::MAX_SCALE);
        (scale != self.scale).then(|| Self { origin: at - (at - self.origin) * (scale / self.scale), scale })
    }
}

impl Canvas<'_> {
    fn base(&self, size: Size) -> Point {
        let m = &self.metrics;
        let pad = m.pad * 2.0;
        Point::new(pad, if size.height >= m.step.height * 4.0 { m.step.height } else { pad })
    }

    fn transform(&self, size: Size) -> Transform {
        let m = &self.metrics;
        let (base, pan) = (self.base(size), self.ui.pan);
        let (pad, top) = (base.x, base.y);
        if let Some(scale) = self.ui.scale { return Transform { origin: base + pan, scale }; }
        let ext = self.scene.nodes.iter().fold(Rectangle::with_size(Size::ZERO), |ext, node| ext.union(&node.rect));
        let height = (size.height - top - m.size.height).max(m.pad);
        let width = (size.width - 2.0 * pad).max(m.pad);
        let scale = (width / ext.width.max(m.size.width)).min(height / ext.height.max(m.size.height)).min(1.0);
        Transform { origin: Point::new(pad - ext.x * scale, top - ext.y * scale) + pan, scale }
    }

    fn rect(&self, index: usize, transform: Transform, drag: Option<&Drag>) -> Rectangle {
        let node = &self.scene.nodes[index];
        let delta = drag.filter(|d| match &d.hit {
            Hit::Space => true,
            Hit::Node(id) => {
                let mut item = node;
                while let Some(parent) = item.parent { item = &self.scene.nodes[parent]; }
                item.top && &item.id == id
            }
            Hit::Edge(_) => false,
        }).map_or(Vector::ZERO, |d| d.delta);
        Rectangle::new(
            transform.origin + Vector::new(node.rect.x, node.rect.y) * transform.scale + delta,
            Size::new(node.rect.width * transform.scale, node.rect.height * transform.scale),
        )
    }

    fn hit(&self, at: Point, t: Transform) -> Hit {
        if let Some(node) = self.scene.nodes.iter().enumerate().rev().find(|(i, node)| {
            node.kind != Draft::Deleted && self.rect(*i, t, None).contains(at)
        }) { return Hit::Node(node.1.id.clone()); }
        if self.ui.editor.editing() {
            for line in &self.scene.links {
                let Some(edge) = line.edge else { continue };
                let curve = self.curve(line, t, None);
                let mid = curve.at(0.5);
                let distance = |a: Point| (a.x - at.x).hypot(a.y - at.y);
                if distance(mid) < self.metrics.pad * 1.5 || (1..16).any(|n| distance(curve.at(n as f32 / 16.0)) < self.metrics.pad * 0.7) {
                    return Hit::Edge(edge);
                }
            }
        }
        Hit::Space
    }

    fn curve(&self, line: &Line<'_>, t: Transform, drag: Option<&Drag>) -> Curve {
        let a = self.rect(line.from, t, drag);
        let b = self.rect(line.to, t, drag);
        Curve::between(a, b, self.metrics.pad * t.scale, line.lane as f32, line.from == line.to || (line.limit.is_some() && b.x <= a.x))
    }
}

impl canvas::Program<Msg> for Canvas<'_> {
    type State = Gesture;

    fn update(&self, state: &mut Gesture, event: &Event, bounds: Rectangle, cursor: mouse::Cursor) -> Option<canvas::Action<Msg>> {
        let t = self.transform(bounds.size());
        let drag_at = || cursor.land().position_from(bounds.position());
        match event {
            Event::Window(iced::window::Event::RedrawRequested(now)) => {
                let viewport = Rectangle::with_size(bounds.size());
                if motion::reduced() || !self.scene.nodes.iter().enumerate().any(|(i, node)| {
                    node.state == NodeState::Running && node.kind != Draft::Deleted && viewport.intersects(&self.rect(i, t, state.drag.as_ref()))
                }) {
                    state.animation = None;
                    return None;
                }
                let (start, phase) = state.animation.get_or_insert((*now, 0.0));
                *phase = (now.saturating_duration_since(*start).as_secs_f32() / 2.4).fract();
                Some(canvas::Action::request_redraw_at(*now + Duration::from_millis(33)))
            }
            Event::Mouse(mouse::Event::ButtonPressed(mouse::Button::Left)) => {
                let at = cursor.position_in(bounds)?;
                state.drag = Some(Drag { hit: self.hit(at, t), start: at, delta: Vector::ZERO });
                Some(canvas::Action::capture())
            }
            Event::Mouse(mouse::Event::CursorMoved { .. }) => {
                let drag = state.drag.as_mut()?;
                match &drag.hit {
                    Hit::Node(id) if !self.movable || self.ui.editor.connect.is_some() || id.contains('/') => return None,
                    Hit::Edge(_) => return None,
                    _ => {}
                }
                drag.delta = drag_at()? - drag.start;
                Some(canvas::Action::request_redraw().and_capture())
            }
            Event::Mouse(mouse::Event::ButtonReleased(mouse::Button::Left)) => {
                let drag = state.drag.take()?;
                let moved = drag.delta.x.hypot(drag.delta.y) >= self.metrics.pad / 2.0;
                let msg = match drag.hit {
                    Hit::Node(id) if !moved => Some(Msg::Select(id)),
                    Hit::Node(id) => {
                        let (x, y) = self.ui.position(&id);
                        Some(Msg::Place(id, (x + drag.delta.x / (self.metrics.step.width * t.scale),
                            y + drag.delta.y / (self.metrics.step.height * t.scale))))
                    }
                    Hit::Space if moved => Some(Msg::Pan(self.ui.pan + drag.delta)),
                    Hit::Space => Some(message(Edit::Close)),
                    Hit::Edge(index) => Some(message(Edit::EditEdge(index))),
                };
                Some(msg.map_or_else(canvas::Action::request_redraw, canvas::Action::publish).and_capture())
            }
            Event::Window(iced::window::Event::Unfocused) if state.drag.take().is_some() => Some(canvas::Action::request_redraw()),
            Event::Mouse(mouse::Event::WheelScrolled { delta }) => {
                let at = cursor.position_in(bounds)?;
                let steps = match delta { mouse::ScrollDelta::Lines { y, .. } => *y, mouse::ScrollDelta::Pixels { y, .. } => *y / WHEEL_PIXELS };
                let Some(zoomed) = t.zoomed(at, steps) else { return Some(canvas::Action::capture()) };
                Some(canvas::Action::publish(Msg::Zoom(Zoom::At(zoomed.scale, zoomed.origin - self.base(bounds.size())))).and_capture())
            }
            _ => None,
        }
    }

    fn mouse_interaction(&self, state: &Gesture, bounds: Rectangle, cursor: mouse::Cursor) -> mouse::Interaction {
        if state.drag.as_ref().is_some_and(|d| d.delta != Vector::ZERO) { mouse::Interaction::Grabbing }
        else if let Some(at) = cursor.position_in(bounds) {
            match self.hit(at, self.transform(bounds.size())) { Hit::Space => mouse::Interaction::Grab, _ => mouse::Interaction::Pointer }
        } else { mouse::Interaction::default() }
    }

    fn draw(&self, state: &Gesture, renderer: &Renderer, theme: &Theme, bounds: Rectangle, _: mouse::Cursor) -> Vec<canvas::Geometry> {
        let mut frame = Frame::new(renderer, bounds.size());
        let theme = for_theme(theme);
        let viewport = Rectangle::with_size(bounds.size());
        let t = self.transform(bounds.size());
        let drag = state.drag.as_ref();
        let rect = |i| self.rect(i, t, drag);
        let focus = |node: &BoxNode<'_>| [self.ui.focus.as_deref(), self.ui.path.as_deref(), self.ui.editor.connect.as_deref()].contains(&Some(node.id.as_str()))
            || (node.top && self.selected == Some(node.node.id.as_str()));
        frame.fill_rectangle(Point::ORIGIN, viewport.size(), theme.color(C::Side));
        for (i, node) in self.scene.nodes.iter().enumerate().filter(|(_, n)| n.grouped) {
            let r = rect(i);
            if viewport.intersects(&r) { draw_box(&mut frame, &theme, r, t.scale, node, focus(node), state.animation.map(|(_, phase)| phase)); }
        }
        for line in &self.scene.links {
            let picked = line.edge.is_some() && line.edge == self.ui.editor.edge();
            let label = match (line.outcome, line.limit) {
                ("", _) => "pick outcome…".into(), (on, Some(max)) => format!("{on}  max {max}"), (on, None) => on.to_owned(),
            };
            let curve = self.curve(line, t, drag);
            if viewport.intersects(&curve.bounds()) {
                let role = if line.invalid { C::Danger } else if picked || line.limit.is_some() { C::Accent }
                    else { runs::outcome_tone(line.outcome).role() };
                draw_link(&mut frame, &theme, curve, role, line.outcome == "after" || line.invalid, t.scale, label);
            }
        }
        let drag_id = drag.and_then(|d| if let Hit::Node(id) = &d.hit { Some(id) } else { None });
        let draw = |frame: &mut Frame, i, node: &BoxNode<'_>| {
            let r = rect(i);
            if viewport.intersects(&r) {
                draw_box(frame, &theme, r, t.scale, node, focus(node), state.animation.map(|(_, phase)| phase));
            }
        };
        for (i, node) in self.scene.nodes.iter().enumerate().filter(|(_, n)| !n.grouped && Some(&n.id) != drag_id) { draw(&mut frame, i, node); }
        if let Some((i, node)) = drag_id.and_then(|id| self.scene.nodes.iter().enumerate().find(|(_, node)| &node.id == id && !node.grouped)) {
            draw(&mut frame, i, node);
        }
        vec![frame.into_geometry()]
    }
}

fn draw_box(frame: &mut Frame, t: &TokenSet, rect: Rectangle, zoom: f32, b: &BoxNode<'_>, selected: bool, phase: Option<f32>) {
    let pad = t.space(S::Xs) * zoom;
    let radius = t.radius(RadiusRole::Row) * zoom / 2.0;
    let role = runs::state_role(b.state);
    let dim = if b.kind == Draft::Deleted { t.alpha(AlphaRole::Disabled) } else { 1.0 };
    let box_path = |r: Rectangle| Path::rounded_rectangle(r.position(), r.size(), radius.into());
    let outline = box_path(rect);
    let running = b.state == NodeState::Running && b.kind != Draft::Deleted;
    let dashed = b.kind != Draft::Saved || b.grouped || matches!(b.state, NodeState::Asked | NodeState::Cancelled);
    let border = if b.invalid { C::Danger } else if b.kind == Draft::New { C::Accent }
        else if matches!(b.state, NodeState::Held | NodeState::Asked | NodeState::Failed | NodeState::Cancelled) || running { role }
        else { C::LineStrong };
    if b.node.for_each.is_some() && !b.grouped {
        for i in [2.0, 1.0] {
            let r = Rectangle::new(rect.position() + Vector::new(pad, -pad) * (i / 2.0), rect.size());
            let path = box_path(r);
            frame.fill(&path, t.color(C::Raised));
            frame.stroke(&path, Stroke::default().with_color(t.color(C::Line)));
        }
        if let Some(source) = &b.node.for_each {
            text_at(frame, t, &format!("for each {source}"), T::Caption, C::Text3, Point::new(rect.x, rect.y - pad * 4.0), rect.width * 2.0, zoom, TextAlign::Left, dim);
        }
    }
    frame.fill(&outline, t.color(C::Raised).scale_alpha(dim));
    if matches!(b.state, NodeState::Held | NodeState::Failed) && b.kind != Draft::Deleted {
        frame.fill(&outline, t.color(role).scale_alpha(t.alpha(AlphaRole::Tint) / 3.0));
    }
    let segments = [pad, pad * 0.6];
    let mut stroke = Stroke::default().with_color(t.color(border).scale_alpha(if running && phase.is_some() { dim * 0.55 } else { dim }));
    if dashed { stroke.line_dash = LineDash { segments: &segments, offset: 0 }; }
    frame.stroke(&outline, stroke);
    if selected {
        frame.stroke(&box_path(Rectangle::new(rect.position() - Vector::new(pad / 2.0, pad / 2.0), Size::new(rect.width + pad, rect.height + pad))),
            Stroke::default().with_color(t.color(C::Accent)));
    }
    if matches!(&b.node.kind, NodeKind::Graph { .. }) && !b.grouped {
        let r = Rectangle::new(rect.position() + Vector::new(pad / 2.0, pad / 2.0), Size::new(rect.width - pad, rect.height - pad));
        frame.stroke(&box_path(r), Stroke::default().with_color(t.color(border).scale_alpha(dim)));
    }
    if !b.node.after.is_empty() {
        frame.fill_rectangle(Point::new(rect.x, rect.y + pad), Size::new(pad / 2.0, rect.height - 2.0 * pad), t.color(C::Text3).scale_alpha(dim));
    }
    if running {
        if let Some(phase) = phase {
            let length = (rect.width + rect.height) * 2.0;
            // Iced's dash offset indexes the dash array, so move the segment along the perimeter explicitly.
            let path = border_segment(rect, length * phase, length * 0.19);
            frame.stroke(&path, Stroke::default().with_color(t.color(C::Accent)).with_width((2.0 * zoom).max(1.0)));
        }
    }
    let left = rect.x + pad * 1.4;
    let right = rect.x + rect.width - pad * 1.4;
    let y = rect.y + pad;
    let line = (t.text(T::Caption) * 0.73 + t.space(S::Xs)) * zoom;
    let available = right - left;
    let state = runs::state(b.state);
    let state_width = measure_text_width(state, t.text(T::Caption) * 0.73 * zoom, t.font(T::Caption));
    text_at(frame, t, state, T::Caption, role, Point::new(right, y), available, zoom, TextAlign::Right, dim);
    let title_width = (available - state_width - pad).max(1.0);
    text_at(frame, t, &b.title, T::Mono, C::Text, Point::new(left, y), title_width, zoom, TextAlign::Left, dim);
    if b.kind == Draft::Deleted {
        let xx = left + title_width.min(measure_text_width(&b.title, t.text(T::Mono) * 0.73 * zoom, t.font(T::Mono)));
        frame.stroke(&Path::line(Point::new(left, y + pad), Point::new(xx, y + pad)), Stroke::default().with_color(t.color(C::Text2).scale_alpha(dim)));
    }
    if b.grouped { return; }
    let y = y + line;
    let caption_width = if let Some(visit) = &b.visit {
        text_at(frame, t, visit, T::Caption, C::Text3, Point::new(right, y), available, zoom, TextAlign::Right, dim);
        available - measure_text_width(visit, t.text(T::Caption) * 0.73 * zoom, t.font(T::Caption)) - pad
    } else { available };
    let caption_role = match b.state {
        NodeState::Held | NodeState::Asked | NodeState::Failed => role,
        _ => C::Text3,
    };
    text_at(frame, t, &b.caption, T::Caption, caption_role, Point::new(left, y), caption_width, zoom, TextAlign::Left, dim);
    match b.kind {
        Draft::New | Draft::Deleted => {
            let (word, role) = if b.kind == Draft::New { ("new", C::Accent) } else { ("will be deleted", C::Danger) };
            text_at(frame, t, word, T::Caption, role, Point::new(rect.x, rect.y - pad * 3.3), rect.width, zoom, TextAlign::Left, 1.0);
        }
        Draft::Saved => {}
    }
}

fn border_segment(rect: Rectangle, from: f32, span: f32) -> Path {
    let x = rect.x;
    let y = rect.y;
    let w = rect.width;
    let h = rect.height;
    let period = 2.0 * (w + h);
    let end = from + span;
    let point = |at: f32| {
        let at = at.rem_euclid(period);
        if at <= w { Point::new(x + at, y) }
        else if at <= w + h { Point::new(x + w, y + at - w) }
        else if at <= 2.0 * w + h { Point::new(x + 2.0 * w + h - at, y + h) }
        else { Point::new(x, y + period - at) }
    };
    Path::new(|p| {
        p.move_to(point(from));
        for repeat in [0.0, period] {
            for corner in [w, w + h, w * 2.0 + h, period] {
                let at = repeat + corner;
                if from < at && at < end { p.line_to(point(at)); }
            }
        }
        p.line_to(point(end));
    })
}

#[derive(Clone, Copy)]
struct Curve([Point; 4]);

impl Curve {
    fn between(a: Rectangle, b: Rectangle, pad: f32, lane: f32, back: bool) -> Self {
        if back {
            let start = Point::new(a.center_x() + pad * 2.0, a.y);
            let end = Point::new(b.center_x() - pad * 2.0, b.y);
            let y = a.y.min(b.y) - pad * (4.0 + lane * 1.6);
            return Self([start, Point::new(start.x, y), Point::new(end.x, y), end]);
        }
        let shift = lane * pad;
        let start = port(a, b.center(), shift);
        let end = port(b, a.center(), shift);
        let delta = end - start;
        let (c, d) = if (start.x - a.center_x()).abs() > (start.y - a.center_y()).abs() {
            let mid = start.x + delta.x / 2.0;
            (Point::new(mid, start.y), Point::new(mid, end.y))
        } else {
            let mid = start.y + delta.y / 2.0;
            (Point::new(start.x, mid), Point::new(end.x, mid))
        };
        Self([start, c, d, end])
    }

    fn at(self, u: f32) -> Point {
        let v = 1.0 - u;
        let [a, b, c, d] = self.0;
        Point::new(v.powi(3) * a.x + 3.0 * v * v * u * b.x + 3.0 * v * u * u * c.x + u.powi(3) * d.x,
            v.powi(3) * a.y + 3.0 * v * v * u * b.y + 3.0 * v * u * u * c.y + u.powi(3) * d.y)
    }

    fn bounds(self) -> Rectangle {
        let [a, ..] = self.0;
        let (l, t, r, b) = self.0.into_iter().fold((a.x, a.y, a.x, a.y), |(l, t, r, b), p| {
            (l.min(p.x), t.min(p.y), r.max(p.x), b.max(p.y))
        });
        Rectangle::new(Point::new(l - 1.0, t - 1.0), Size::new(r - l + 2.0, b - t + 2.0))
    }
}

fn draw_link(frame: &mut Frame, t: &TokenSet, curve: Curve, role: C, dashed: bool, zoom: f32, label: String) {
    let [a, c, d, b] = curve.0;
    let color = t.color(role);
    let pad = t.space(S::Xs) * zoom;
    let mut stroke = Stroke::default().with_color(color.scale_alpha(if dashed { 0.55 } else { 0.78 }));
    let segments = [pad, pad * 0.7];
    if dashed { stroke.line_dash = LineDash { segments: &segments, offset: 0 }; }
    frame.stroke(&Path::new(|p| { p.move_to(a); p.bezier_curve_to(c, d, b); }), stroke);
    let delta = b - curve.at(0.94);
    let length = delta.x.hypot(delta.y);
    if length > f32::EPSILON {
        let unit = Vector::new(delta.x / length, delta.y / length);
        let base = b - unit * (pad + 1.0);
        let wing = Vector::new(-unit.y, unit.x) * (pad / 2.0);
        frame.fill(&Path::new(|p| { p.move_to(b); p.line_to(base + wing); p.line_to(base - wing); p.close(); }), color);
    }
    let center = curve.at(0.5);
    let y = center.y - pad * 2.1;
    let width = measure_text_width(&label, t.text(T::Caption) * 0.73 * zoom, t.font(T::Caption));
    frame.fill_rectangle(Point::new(center.x - width / 2.0 - pad / 2.0, y), Size::new(width + pad, pad * 2.1), t.color(C::Side));
    text_at(frame, t, &label, T::Caption, role, Point::new(center.x, y), width + pad, zoom, TextAlign::Center, 1.0);
}

fn port(rect: Rectangle, toward: Point, shift: f32) -> Point {
    let c = rect.center();
    let delta = toward - c;
    let dx = delta.x.abs() / rect.width;
    let dy = delta.y.abs() / rect.height;
    if dx >= dy { Point::new(c.x + rect.width * delta.x.signum() / 2.0, c.y + shift.min(rect.height / 3.0)) }
    else { Point::new(c.x + shift.min(rect.width / 3.0), c.y + rect.height * delta.y.signum() / 2.0) }
}

enum TextAlign { Left, Center, Right }

fn text_at(frame: &mut Frame, t: &TokenSet, content: &str, role: T, tone: C, position: Point, max_width: f32, zoom: f32, align: TextAlign, dim: f32) {
    if content.is_empty() || max_width <= 1.0 { return; }
    let (size, font) = (t.text(role) * 0.73 * zoom, t.font(role));
    let content = if let Some((first, _)) = content.split_once(['\n', '\r']) { format!("{first}…") } else { content.to_owned() };
    let content = if measure_text_width(&content, size, font) > max_width { ellipsize_text(&content, max_width, size, font, EllipsisMode::End) } else { content };
    let align_x = match align {
        TextAlign::Left => iced::advanced::text::Alignment::Left,
        TextAlign::Center => iced::advanced::text::Alignment::Center,
        TextAlign::Right => iced::advanced::text::Alignment::Right,
    };
    frame.fill_text(canvas::Text { content, position, max_width, color: t.color(tone).scale_alpha(dim), size: size.into(), font, align_x, ..Default::default() });
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn wheel_zoom_keeps_the_point_under_the_cursor_and_stops_at_the_limits() {
        let t = Transform { origin: Point::new(40.0, 30.0), scale: 1.0 };
        let at = Point::new(300.0, 200.0);
        let graph = |t: Transform| (at - t.origin) * (1.0 / t.scale);
        for steps in [1.0, -1.0, 2.5] {
            let zoomed = t.zoomed(at, steps).unwrap();
            assert!((zoomed.scale > t.scale) == (steps > 0.0));
            let (before, after) = (graph(t), graph(zoomed));
            assert!((before.x - after.x).abs() < 1e-3 && (before.y - after.y).abs() < 1e-3, "{before:?} vs {after:?}");
        }
        assert_eq!(Transform { scale: runs::MAX_SCALE, ..t }.zoomed(at, 1.0), None);
        assert_eq!(Transform { scale: runs::MIN_SCALE, ..t }.zoomed(at, -1.0), None);
    }
}
