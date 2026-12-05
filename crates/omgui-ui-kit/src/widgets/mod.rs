mod form;
mod popover;
mod virtual_list;

pub use form::{Field, Form, action, check, confirm, dot, editor, errors, field, form_view, labeled, list_editor, move_item, pick, reorder, scroll, section, status};
pub use popover::popover;
pub use virtual_list::{Heights, VirtualList, scroll_target};

use crate::icons::tinted;
use crate::style::{self, ButtonKind, MeterPart, Surface, Tone};
use crate::theme::{AlphaRole, ColorRole, LayoutRole, Paint, RadiusRole, SpaceRole, TextRole, for_theme, sp, text_size as size, tokens};
use iced::advanced::layout::{self, Layout};
use iced::advanced::widget::{Operation, Tree, Widget};
use iced::advanced::{Clipboard, Shell, overlay, renderer};
use iced::widget::{Space, button, column, container, mouse_area, row, rule, stack, text, tooltip};
use iced::{Alignment, Element, Event, Fill, FillPortion, Length, Padding, Rectangle, Size, Theme, Vector, border, mouse};
use crate::icons::Icon;

/// Token size + token font + token line height; inherits its colour (use inside buttons, or chain .style/.color).
pub fn plain<'a>(s: impl text::IntoFragment<'a>, r: TextRole) -> text::Text<'a> {
    text(s).size(size(r)).font(tokens().font(r)).line_height(text::LineHeight::Relative(tokens().line_height))
}

/// `plain` with the `font.mono` family (keeps role `r`'s size).
pub fn code<'a>(s: impl text::IntoFragment<'a>, r: TextRole) -> text::Text<'a> {
    plain(s, r).font(tokens().font(TextRole::Mono))
}

/// Unchanged signature; now = plain(s, r).style(style::text(tone)), so it also gets the token line height.
pub fn label<'a>(s: impl text::IntoFragment<'a>, r: TextRole, tone: Tone) -> text::Text<'a> {
    plain(s, r).style(style::text(tone))
}

pub fn card<'a, M: 'a>(content: impl Into<Element<'a, M>>) -> container::Container<'a, M> {
    container(content).padding(style::surface_padding(Surface::Card, sp(SpaceRole::M))).style(style::container(Surface::Card))
}

pub fn badge<'a, M: 'a>(s: impl text::IntoFragment<'a>, tone: Tone) -> Element<'a, M> {
    container(label(s, TextRole::Caption, tone).wrapping(text::Wrapping::None)).padding(style::surface_padding(Surface::Badge, Padding::ZERO.left(sp(SpaceRole::Xs)).right(sp(SpaceRole::Xs)))).style(style::container(Surface::Badge)).into()
}

pub fn text_button<'a, M: Clone + 'a>(s: impl text::IntoFragment<'a>, kind: ButtonKind, on: Option<M>) -> Element<'a, M> { action(s, kind, on).into() }

pub fn icon_button<'a, M: Clone + 'a>(icon: Icon, hint: &'a str, on: Option<M>) -> Element<'a, M> {
    let b = button(tinted(icon, TextRole::Body, Tone::Muted)).padding(style::button_padding(ButtonKind::Ghost, sp(SpaceRole::Xs))).style(style::button(ButtonKind::Ghost)).on_press_maybe(on);
    tip(b, hint, tooltip::Position::Bottom)
}

pub fn tip<'a, M: 'a>(content: impl Into<Element<'a, M>>, tip: impl text::IntoFragment<'a>, position: tooltip::Position) -> Element<'a, M> {
    let bubble = container(label(tip, TextRole::Caption, Tone::Normal)).padding(style::surface_padding(Surface::Tooltip, [sp(SpaceRole::Xs), sp(SpaceRole::S)])).style(style::container(Surface::Tooltip));
    tooltip(content, bubble, position).into()
}

pub fn tip_if_cut<'a, M: 'a>(el: Element<'a, M>, shown: &str, full: &str) -> Element<'a, M> {
    if shown == full {
        return el;
    }
    tip(el, full.to_owned(), tooltip::Position::Bottom)
}

pub fn menu_row<'a, M: Clone + 'a>(icon: Option<Icon>, s: impl text::IntoFragment<'a>, selected: bool, on: M) -> Element<'a, M> {
    let mut r = row![].spacing(sp(SpaceRole::S)).align_y(Alignment::Center);
    if let Some(i) = icon { r = r.push(tinted(i, TextRole::Body, Tone::Muted)) }
    row_button(r.push(label(s, TextRole::Body, Tone::Normal)), selected, on)
}

pub fn two_line_row<'a, M: Clone + 'a>(title: impl text::IntoFragment<'a>, detail: impl text::IntoFragment<'a>, selected: bool, on: M) -> Element<'a, M> {
    row_button(column![label(title, TextRole::Body, Tone::Normal), label(detail, TextRole::Caption, Tone::Faint)], selected, on)
}

pub fn row_button<'a, M: Clone + 'a>(content: impl Into<Element<'a, M>>, selected: bool, on: M) -> Element<'a, M> {
    button(content).width(Fill).padding(style::button_padding(ButtonKind::Row { selected }, [sp(SpaceRole::Xs), sp(SpaceRole::S)])).style(style::button(ButtonKind::Row { selected })).on_press(on).into()
}

pub fn mono_block<'a, M: 'a>(s: impl text::IntoFragment<'a>) -> Element<'a, M> {
    container(label(s, TextRole::Mono, Tone::Normal)).width(Fill).padding(style::surface_padding(Surface::Well, sp(SpaceRole::S))).style(style::container(Surface::Well)).into()
}

pub fn meter<'a, M: 'a>(fraction: f32) -> Element<'a, M> {
    let f = fraction.clamp(0.0, 1.0);
    let part = if f >= 0.8 { MeterPart::Danger } else if f >= 0.5 { MeterPart::Warn } else { MeterPart::Fill };
    let filled = (f * 1000.0) as u16;
    let bar = container(Space::new()).width(FillPortion(filled.max(1))).height(Fill).padding(style::meter_padding(part)).style(style::meter(part));
    let bar = row![bar, Space::new().width(FillPortion(1000 - filled.min(999)))];
    container(bar).width(Fill).height(sp(SpaceRole::Xs) + 2.0).padding(style::meter_padding(MeterPart::Track)).style(style::meter(MeterPart::Track)).into()
}

pub fn section_header<'a, M: 'a>(title: impl text::IntoFragment<'a>, actions: impl IntoIterator<Item = Element<'a, M>>) -> Element<'a, M> {
    let head = row![label(title, TextRole::Heading, Tone::Normal), Space::new().width(Fill)].align_y(Alignment::Center);
    head.extend(actions).spacing(sp(SpaceRole::S)).into()
}

pub fn collapsible<'a, M: Clone + 'a>(title: impl text::IntoFragment<'a>, open: bool, toggle: M, body: impl FnOnce() -> Element<'a, M>) -> Element<'a, M> {
    let chevron = tinted(if open { Icon::ChevronDown } else { Icon::ChevronRight }, TextRole::Caption, Tone::Muted);
    let head = button(row![chevron, label(title, TextRole::Label, Tone::Muted)].spacing(sp(SpaceRole::Xs)).align_y(Alignment::Center));
    let head = head.padding(style::button_padding(ButtonKind::Flat, Padding::ZERO)).style(style::button(ButtonKind::Flat)).on_press(toggle);
    if open { column![head, body()].spacing(sp(SpaceRole::Xs)).into() } else { head.into() }
}

pub struct Tab<'a, M> {
    pub label: &'a str,
    pub icon: Option<Icon>,
    pub active: bool,
    pub on: M,
    pub id: Option<String>,
    pub trailing: Option<Element<'a, M>>,
}

fn tab_pill<'a, M: Clone + 'a>(t: Tab<'a, M>, tracked: bool) -> Element<'a, M> {
    let mut r = row![].spacing(sp(SpaceRole::Xs)).align_y(Alignment::Center);
    if let Some(i) = t.icon { r = r.push(tinted(i, TextRole::Label, if t.active { Tone::Normal } else { Tone::Muted })) }
    let r = r.push(plain(t.label, TextRole::Label));
    let kind = ButtonKind::Tab { active: t.active };
    let pill = button(r).padding(style::button_padding(kind, [sp(SpaceRole::Xs), sp(SpaceRole::S)]));
    let pill = if tracked {
        let paint = style::button(kind);
        pill.style(move |theme, _| paint(theme, iced::widget::button::Status::Active))
    } else {
        pill.style(style::button(kind)).on_press(t.on)
    };
    let pill = match t.id { Some(id) => container(pill).id(id), None => container(pill) };
    row![pill].push(t.trailing).align_y(Alignment::Center).into()
}

pub fn tab_strip<'a, M: Clone + 'a>(tabs: impl IntoIterator<Item = Tab<'a, M>>) -> Element<'a, M> {
    row(tabs.into_iter().map(|t| tab_pill(t, false))).spacing(sp(SpaceRole::Xs)).align_y(Alignment::Center).into()
}

/// Uses the ordinary tab presentation, but delegates selection to the drag tracker.
pub fn tab_strip_tracked<'a, M: Clone + 'a>(
    tabs: impl IntoIterator<Item = Tab<'a, M>>,
    press: impl Fn(usize) -> M,
    enter: impl Fn(usize) -> M,
    leave: impl Fn(usize) -> M,
    hovered: Option<usize>,
    trailing: bool,
) -> Element<'a, M> {
    let pills = tabs.into_iter().enumerate().map(|(i, t)| {
        let pill = mouse_area(tab_pill(t, true)).on_press(press(i)).on_enter(enter(i)).on_exit(leave(i)).interaction(mouse::Interaction::Pointer);
        if hovered == Some(i) {
            let align = if trailing { Alignment::End } else { Alignment::Start };
            let marker = container(
                container(Space::new()).width(3).height(Fill).style(drop_marker()),
            )
            .width(Fill)
            .height(Fill)
            .align_x(align);
            stack![pill, marker].into()
        } else {
            stack![pill].into()
        }
    });
    row(pills).spacing(sp(SpaceRole::Xs)).align_y(Alignment::Center).into()
}

/// Width of the app's own scrollbars (`layout.scrollbar.width`), clamped to 2–24 px.
pub fn scrollbar_width() -> f32 { tokens().layout(LayoutRole::ScrollbarWidth).clamp(2.0, 24.0) }

pub fn tab_scroll<'a, M: 'a>(tabs: impl Into<Element<'a, M>>) -> iced::widget::Scrollable<'a, M> {
    let bar = iced::widget::scrollable::Scrollbar::new().width(scrollbar_width()).scroller_width(scrollbar_width()).spacing(iced::Pixels::ZERO);
    iced::widget::scrollable(tabs).direction(iced::widget::scrollable::Direction::Horizontal(bar)).style(style::scrollbar).width(Fill)
}

fn drop_marker() -> impl Fn(&Theme) -> container::Style {
    move |theme| container::Style {
        background: Some(for_theme(theme).paint(Paint::Alpha(ColorRole::Accent, AlphaRole::Tint)).into()),
        border: border::rounded(for_theme(theme).radius(RadiusRole::Chip)),
        ..container::Style::default()
    }
}

pub fn side_nav<'a, T: Copy + PartialEq, M: Clone + 'a>(title: Option<&'a str>, items: &[(T, &'static str, Option<&'static str>)], selected: T, on: impl Fn(T) -> M, body: Element<'a, M>) -> Element<'a, M> {
    let mut nav = column![].push(title.map(|t| container(label(t, TextRole::Heading, Tone::Normal)).padding(sp(SpaceRole::S)))).spacing(sp(SpaceRole::Xs));
    let mut group = None;
    for &(item, name, heading) in items {
        if heading.is_some() && heading != group {
            group = heading;
            nav = nav.push(container(label(heading.unwrap_or_default(), TextRole::Caption, Tone::Faint)).padding(sp(SpaceRole::S)));
        }
        nav = nav.push(menu_row(None, name, item == selected, on(item)));
    }
    let nav = container(nav).width(tokens().layout(LayoutRole::NavWidth) * 0.75).height(Fill).padding(sp(SpaceRole::S));
    row![nav.style(style::container(Surface::Side)), rule::vertical(1).style(style::rule), container(body).width(Fill).height(Fill).padding(sp(SpaceRole::L))].into()
}


pub fn width_responsive<'a, M, T, R>(
    view: impl Fn(f32) -> Element<'a, M, T, R> + 'a,
) -> Element<'a, M, T, R>
where
    M: 'a,
    T: 'a,
    R: renderer::Renderer + 'a,
{
    Element::new(WidthResponsive { view: Box::new(view), content: None })
}

struct WidthResponsive<'a, M, T, R> {
    view: Box<dyn Fn(f32) -> Element<'a, M, T, R> + 'a>,
    content: Option<(f32, Element<'a, M, T, R>)>,
}

impl<M, T, R: renderer::Renderer> Widget<M, T, R> for WidthResponsive<'_, M, T, R> {
    fn children(&self) -> Vec<Tree> {
        self.content.as_ref().map(|(_, el)| Tree::new(el)).into_iter().collect()
    }

    fn diff(&self, tree: &mut Tree) {
        if let Some((_, el)) = &self.content {
            tree.diff_children(&[el.as_widget()]);
        }
    }

    fn size(&self) -> Size<Length> { Size::new(Length::Fill, Length::Shrink) }

    fn size_hint(&self) -> Size<Length> { Size::new(Length::Fill, Length::Shrink) }

    fn layout(&mut self, tree: &mut Tree, renderer: &R, limits: &layout::Limits) -> layout::Node {
        let width = limits.max().width;
        if self.content.as_ref().is_none_or(|(w, _)| *w != width) {
            let el = (self.view)(width);
            tree.diff_children(&[el.as_widget()]);
            self.content = Some((width, el));
        }
        let (_, el) = self.content.as_mut().expect("just built");
        let child_limits = layout::Limits::new(Size::ZERO, limits.max());
        el.as_widget_mut().layout(&mut tree.children[0], renderer, &child_limits)
    }

    fn update(&mut self, tree: &mut Tree, event: &Event, layout: Layout<'_>, cursor: mouse::Cursor, renderer: &R, clipboard: &mut dyn Clipboard, shell: &mut Shell<'_, M>, viewport: &Rectangle) {
        if let (Some((_, el)), Some(child_tree)) = (&mut self.content, tree.children.first_mut()) {
            el.as_widget_mut().update(child_tree, event, layout, cursor, renderer, clipboard, shell, viewport);
        }
    }

    fn mouse_interaction(&self, tree: &Tree, layout: Layout<'_>, cursor: mouse::Cursor, viewport: &Rectangle, renderer: &R) -> mouse::Interaction {
        match (&self.content, tree.children.first()) {
            (Some((_, el)), Some(child_tree)) => el.as_widget().mouse_interaction(child_tree, layout, cursor, viewport, renderer),
            _ => mouse::Interaction::default(),
        }
    }

    fn draw(&self, tree: &Tree, renderer: &mut R, theme: &T, style: &renderer::Style, layout: Layout<'_>, cursor: mouse::Cursor, viewport: &Rectangle) {
        if let (Some((_, el)), Some(child_tree)) = (&self.content, tree.children.first()) {
            el.as_widget().draw(child_tree, renderer, theme, style, layout, cursor, viewport);
        }
    }

    fn operate(&mut self, tree: &mut Tree, layout: Layout<'_>, renderer: &R, operation: &mut dyn Operation) {
        if let (Some((_, el)), Some(child_tree)) = (&mut self.content, tree.children.first_mut()) {
            el.as_widget_mut().operate(child_tree, layout, renderer, operation);
        }
    }

    fn overlay<'b>(&'b mut self, tree: &'b mut Tree, layout: Layout<'b>, renderer: &R, viewport: &Rectangle, translation: Vector) -> Option<overlay::Element<'b, M, T, R>> {
        match (&mut self.content, tree.children.first_mut()) {
            (Some((_, el)), Some(child_tree)) => el.as_widget_mut().overlay(child_tree, layout, renderer, viewport, translation),
            _ => None,
        }
    }
}
