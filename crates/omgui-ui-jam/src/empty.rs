use iced::widget::{column, container, rich_text, span};
use iced::{Element, Fill, Task};
use omgui_ui_core::{app::{App, Message}, shell};
use omgui_ui_kit::{style::{self, ButtonKind, Surface, Tone}, theme::{ColorRole as C, SpaceRole as S, TextRole as T, sp, text_size, tokens}, widgets as w};
use omgui_ui_session::{hooks, sessions::StateAccess as _};

pub(super) fn notice(text: &str) -> Element<'_, Message> {
    container(w::label(text, T::Body, Tone::Muted)).padding(sp(S::M)).into()
}

pub(super) fn no_jam(_: &App) -> Element<'_, Message> {
    let t = tokens();
    let muted = t.color(C::Text2);
    let mono = t.font(T::Mono);
    let heading = w::label("No jam in this session", T::Heading, Tone::Normal)
        .font(iced::Font { weight: iced::font::Weight::Semibold, ..t.font(T::Heading) });
    let body = rich_text::<(), _, _, _>([
        span("Send ").color(muted), span("jammin").font(mono).color(muted),
        span(" in the chat. The lead session, every agent it delegates to, and you will share a board. Add a graph name, as in ").color(muted),
        span("jammin soc_bringup").font(mono).color(muted), span(", to run a workflow too.").color(muted),
    ]).size(text_size(T::Body)).font(t.font(T::Body));
    container(column![heading, body,
        w::text_button("Put “jammin” in the composer", ButtonKind::Accent, Some(Message::from(super::Msg::PrimeComposer)))]
        .max_width(sp(S::Xl) * 16.0 + sp(S::M) * 2.0).spacing(sp(S::M))).padding(sp(S::Xl) + sp(S::S))
        .width(Fill).height(Fill).style(style::container(Surface::Ground)).into()
}

pub(super) fn no_graph() -> Element<'static, Message> {
    container(column![w::label("No graph runs", T::Heading, Tone::Normal),
        w::label("Choose a saved jam config above, or select Blank to start a graph.", T::Body, Tone::Muted)]
        .spacing(sp(S::S))).padding(sp(S::Xl)).into()
}

pub(super) fn prime(app: &mut App) -> Task<Message> {
    let key = app.sessions().active.clone();
    let draft = hooks::draft_text(app, key.as_ref());
    let insert = if draft.is_empty() || draft.ends_with(char::is_whitespace) { "jammin" } else { " jammin" };
    Task::batch([shell::open_tab(app, "chat"), hooks::script_insert(app, &key, insert)])
}
