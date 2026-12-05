use iced::widget::{Space, button, column, container, row, rule, scrollable};
use iced::{Center, Element, Fill, Task};
use omgui_jam::run::NodeState;
use omgui_ui_core::app::{App, Message};
use omgui_ui_kit::{style::{self, ButtonKind as B, Surface, Tone}, theme::{ColorRole as C, LayoutRole as L, SpaceRole as S, TextRole as T, for_theme, sp, tokens, width}, widgets as w};
use super::{JamUi, Msg as ShellMsg, Page, Tile, board, current, current_mut, graph, header, open};

#[derive(Clone, Debug)]
pub(super) enum Msg { Menu(bool), Open(Page), Post(String), Review(String, String), MarkAllRead }

fn send(msg: Msg) -> Message { Message::from(ShellMsg::Chip(msg)) }

pub(super) fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let Some(ui) = current_mut(app) else { return Task::none(); };
    ui.chip_open = matches!(msg, Msg::Menu(true));
    match msg {
        Msg::Menu(_) => Task::none(),
        Msg::Open(page) => open(app, Tile::Jam, page),
        Msg::Post(post) => {
            let task = open(app, Tile::Jam, Page::Board);
            Task::batch([task, board::update(app, board::Msg::OpenPost(post))])
        }
        Msg::Review(run, path) => {
            if !ui.live_run().is_some_and(|record| record.id == run) { return Task::none(); }
            let task = open(app, Tile::Jam, Page::Graph);
            Task::batch([task, graph::update(app, graph::Msg::Select(path))])
        }
        Msg::MarkAllRead => header::mark_read(app),
    }
}

fn item<'a>(title: impl iced::widget::text::IntoFragment<'a>, tail: Option<Element<'a, Message>>, msg: Msg) -> Element<'a, Message> {
    w::row_button(row![w::label(title, T::Body, Tone::Muted), Space::new().width(Fill), tail].align_y(Center).spacing(sp(S::S)), false, send(msg))
}

fn mention_count<'a>(count: usize) -> Element<'a, Message> {
    w::label(format!("@{count}"), T::Caption, Tone::Normal).color(tokens().color(C::Mention)).into()
}

fn detail(ui: &JamUi) -> Element<'_, Message> {
    let mentions = ui.unread.iter().filter(|item| item.mentions_me).count();
    let mention = ui.unread.iter().find(|item| item.mentions_me);
    let live = ui.live_run();
    let mut held_nodes = live.into_iter().flat_map(|run| run.nodes.iter().filter(|node| node.state == NodeState::Held).map(move |node| (run, node)));
    let held = held_nodes.clone().count();
    let review = |run: &omgui_jam::run::Run, node: &omgui_jam::run::NodeRun| Msg::Review(run.id.clone(), node.path.clone());
    let first = held_nodes.next();
    let primary = first.map(|(run, node)| review(run, node))
        .or_else(|| mention.or_else(|| ui.unread.first()).map(|item| Msg::Post(item.post.clone())))
        .unwrap_or(Msg::Open(if live.is_some() { Page::Graph } else { Page::Board }));
    let urgency: Option<Element<'_, Message>> = if held > 0 { Some(w::label(format!("approve {held}"), T::Caption, Tone::Warn).into()) }
        else if !ui.unread.is_empty() { Some(row![w::label(format!("{} unread", ui.board.unread_count()), T::Caption, Tone::Muted), (mentions > 0).then(|| mention_count(mentions))].spacing(sp(S::Xs)).into()) }
        else { live.map(|_| w::label("run active", T::Caption, Tone::Accent).into()) };
    let label = row![w::label("Jam", T::Caption, Tone::Normal), urgency].align_y(Center).spacing(sp(S::Xs));
    let primary = button(label).style(style::button(B::Ghost)).padding([sp(S::Xs), sp(S::S)]).on_press(send(primary));
    let menu = ui.chip_open.then(|| {
        let mut items = column![item("Open board", None, Msg::Open(Page::Board)),
            mention.map(|entry| item("Next mention", Some(mention_count(mentions)), Msg::Post(entry.post.clone()))),
            item("Open graph", None, Msg::Open(Page::Graph))];
        items = items.extend(first.into_iter().chain(held_nodes).map(|(run, node)| {
            item(format!("Review {}", node.path), Some(w::label("held", T::Caption, Tone::Warn).into()), review(run, node))
        }));
        items = items.push(rule::horizontal(1).style(style::rule)).push(item("Mark all read", None, Msg::MarkAllRead));
        container(scrollable(items).height(iced::Shrink)).padding(sp(S::Xs)).width(width(L::NavWidth) - sp(S::Gutter)).style(style::container(Surface::Popup)).into()
    });
    let arrow = w::text_button("⌄", B::Ghost, Some(send(Msg::Menu(!ui.chip_open))));
    container(w::popover(row![primary, arrow].align_y(Center), menu).own_width().on_dismiss(send(Msg::Menu(false))))
        .style(move |theme| {
            let mut appearance = style::container(Surface::Well)(theme);
            if held > 0 { appearance.border.color = for_theme(theme).color(C::Warn); }
            appearance
        }).into()
}

pub fn chip(app: &App) -> Option<Element<'_, Message>> {
    if let Some(ui) = current(app) { return Some(detail(ui)); }
    if super::active_root(app).is_none() {
        return Some(row![w::text_button("Jam", B::Secondary, None), w::label("no jam", T::Caption, Tone::Faint)].align_y(Center).spacing(sp(S::S)).into());
    }
    None
}
