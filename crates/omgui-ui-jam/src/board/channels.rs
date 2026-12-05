use std::sync::LazyLock;

use iced::{Alignment, Fill, Length};
use iced::widget::{column, container, row, scrollable, space, svg, text_input};
use omgui_jam::{USER, board::{Board, Channel}};
use omgui_ui_kit::{icons::Icon, style::{self, ButtonKind as B, Surface, Tone}, theme::{ColorRole as C, SpaceRole as S, TextRole as T, sp, text_size, tokens}, widgets as w};

use super::{Counts, E, Msg, NewChannel, State, button, heading, icon, rail, rule};

pub(super) const NAME_INPUT: &str = "jam-channel-name";

pub(super) fn rail_view<'a>(ui: &'a State, board: &'a Board) -> E<'a> {
    let title = row![w::label("CHANNELS", T::Caption, Tone::Faint), space::horizontal(), new_channel()].align_y(Alignment::Center);
    let content = column![title, list(ui, board)].padding(sp(S::S));
    rail(scrollable(content).style(style::scrollbar).height(Fill), text_size(T::Caption) * 16.0, false)
}

fn new_channel<'a>() -> E<'a> { w::tip(button(w::label("+", T::Label, Tone::Muted), B::Ghost, Msg::NewChannel), "New channel", iced::widget::tooltip::Position::Bottom) }

fn list<'a>(ui: &'a State, board: &'a Board) -> E<'a> {
    column(board.channels.iter().map(|channel| {
        let selected = channel.name == ui.channel();
        let counts = ui.counts(&channel.name);
        let content = row![symbol(channel), heading(name(channel), T::Label, if selected || counts.unread > 0 { Tone::Normal } else { Tone::Muted }, counts.unread > 0),
            space::horizontal(), mentions(counts), unread(counts)].spacing(sp(S::Xs)).align_y(Alignment::Center);
        iced::widget::button(content).width(Fill).padding([sp(S::Xs) * 1.5, sp(S::Xs)])
            .style(style::button(B::Row { selected })).on_press(Msg::Channel(channel.name.clone())).into()
    })).into()
}

pub(super) fn header<'a>(ui: &'a State, board: &'a Board, channel: &'a Channel, narrow: bool) -> E<'a> {
    let counts = ui.counts(&channel.name);
    let filters = row![toggle("Unread", counts.unread, ui.unread_only, Msg::Unread),
        toggle(if narrow { "Mentions" } else { "Mentions me" }, counts.mentions, ui.mentions_only, Msg::Mentions),
        narrow.then(space::horizontal), button(w::label(if narrow { "Mark read" } else { "Mark all read" }, T::Caption, Tone::Muted), B::Ghost, Msg::MarkChannelRead)]
        .spacing(sp(S::Xs)).align_y(Alignment::Center);
    let context = row![channel.members.as_ref().map(|_| w::label("private", T::Caption, Tone::Faint)),
        channel.origin.as_ref().map(|origin| button(row![w::label("from node", T::Caption, Tone::Faint),
            w::label(origin, T::Caption, Tone::Accent)].spacing(sp(S::Xs)).align_y(Alignment::Center), B::Ghost, Msg::ChannelOrigin(origin.clone())))].spacing(sp(S::Xs)).align_y(Alignment::Center);
    let bar: E<'_> = if narrow {
        let elsewhere: usize = ui.counts.iter().filter(|(name, _)| name.as_str() != channel.name).map(|(_, count)| count.unread).sum();
        let pick = row![symbol(channel), heading(name(channel), T::Label, Tone::Normal, true), mentions(counts), unread(counts), space::horizontal(),
            (elsewhere > 0).then(|| w::label(format!("{elsewhere} unread elsewhere"), T::Caption, Tone::Faint)), icon(Icon::ChevronDown)]
            .spacing(sp(S::Xs)).align_y(Alignment::Center);
        let pick = iced::widget::button(pick).width(Fill).padding([sp(S::Xs), sp(S::S)])
            .style(style::button(B::Secondary)).on_press(Msg::ChannelPicker);
        let menu = ui.channel_picker.then(|| container(column![list(ui, board), new_channel()]).style(style::container(Surface::Side)));
        container(column![pick, menu, (channel.members.is_some() || channel.origin.is_some()).then_some(context), filters].spacing(sp(S::Xs)))
            .padding(sp(S::S)).into()
    } else {
        let leading = row![symbol(channel), heading(name(channel), T::Body, Tone::Normal, true), context]
            .spacing(sp(S::S)).align_y(Alignment::Center).width(Fill).wrap();
        container(row![leading, filters].spacing(sp(S::S)).align_y(Alignment::Center))
            .padding([sp(S::Xs), sp(S::M)]).width(Fill).into()
    };
    column![bar, rule(C::Line)].into()
}

fn toggle<'a>(label: &str, count: usize, active: bool, msg: Msg) -> E<'a> {
    let label = if count > 0 { format!("{label} {count}") } else { label.to_owned() };
    button(w::label(label, T::Caption, if active { Tone::Normal } else { Tone::Muted }), if active { B::Accent } else { B::Secondary }, msg)
}

fn name(channel: &Channel) -> &str { channel.name.strip_prefix('#').unwrap_or(&channel.name) }

fn symbol(channel: &Channel) -> E<'static> {
    if channel.members.is_none() { return w::label("#", T::Label, Tone::Faint).into(); }
    static LOCK: LazyLock<svg::Handle> = LazyLock::new(|| svg::Handle::from_memory(br#"<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 24 24" fill="none" stroke="black" stroke-width="2" stroke-linejoin="round"><rect x="5" y="11" width="14" height="10" rx="2"/><path d="M8 11V7a4 4 0 0 1 8 0v4"/></svg>"#.as_slice()));
    svg(LOCK.clone()).width(Length::Fixed(text_size(T::Caption))).height(Length::Fixed(text_size(T::Caption))).style(style::tint(Tone::Muted)).into()
}

fn mentions(count: Counts) -> Option<iced::widget::Text<'static>> {
    (count.mentions > 0).then(|| heading(format!("@{}", count.mentions), T::Caption, Tone::Normal, true).color(tokens().color(C::Mention)))
}

fn unread(count: Counts) -> Option<iced::widget::Text<'static>> {
    (count.unread > 0).then(|| w::label(count.unread.to_string(), T::Caption, Tone::Faint))
}

pub(super) fn compose_row(channel: &Channel, narrow: bool) -> E<'_> {
    let content = row![w::label("+", T::Label, Tone::Faint), w::label(format!("New post in {}…", channel.name), T::Label, Tone::Faint),
        space::horizontal(), (!narrow).then(|| w::code("N", T::Caption).color(tokens().color(C::Text3)))].spacing(sp(S::S)).align_y(Alignment::Center);
    iced::widget::button(content).width(Fill).padding([sp(S::Xs), sp(S::S)])
        .style(move |theme, status| {
            let mut button = style::button(B::Secondary)(theme, status);
            if status == iced::widget::button::Status::Active { button.background = Some(omgui_ui_kit::theme::for_theme(theme).color(C::Side).into()); }
            button
        }).on_press(Msg::NewPost).into()
}

pub(super) fn create_view<'a>(draft: &'a NewChannel, board: &'a Board) -> E<'a> {
    let input = text_input("Channel name", &draft.name).id(NAME_INPUT).on_input(Msg::ChannelName).on_submit(Msg::CreateChannel)
        .style(style::input).size(text_size(T::Body)).font(tokens().font(T::Body)).padding(sp(S::S));
    let members = row(board.members.iter().filter(|member| member.id != USER).map(|member| {
        let id = member.id.clone();
        w::check(draft.members.contains(&member.id), format!("@{}", member.label), move |_| Msg::ChannelMember(id.clone())).into()
    })).spacing(sp(S::S)).wrap();
    let ready = !draft.name.trim().trim_start_matches('#').is_empty();
    w::card(column![input, members, row![space::horizontal(), w::text_button("Cancel", B::Ghost, Some(Msg::CancelChannel)),
        w::text_button("Create channel", B::Primary, ready.then_some(Msg::CreateChannel))].spacing(sp(S::Xs))].spacing(sp(S::S))).width(Fill).into()
}
