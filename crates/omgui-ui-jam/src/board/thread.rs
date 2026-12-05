use std::{borrow::Cow, sync::Arc};

use iced::{Alignment, Fill, Length, Padding, keyboard::{Key, key::Named}};
use iced::widget::{column, container, markdown, rich_text, row, rule as widget_rule, space, stack, text, text_editor, text_input};
use omgui_jam::{USER, board::{Board, CONTENT_MAX, Post, TITLE_MAX}};
use omgui_ui_kit::{icons::Icon, style::{self, ButtonKind as B, Surface, Tone}, text::format_clock, theme::{self, AlphaRole, ColorRole as C, LineRole, SpaceRole as S, TextRole as T, sp, text_size, tokens}, widgets as w};

use super::{DraftKey, E, Msg, State, button, heading, icon, rule};

pub(super) fn view<'a>(ui: &'a State, board: &'a Board, post: &'a Post, narrow: bool) -> E<'a> {
    let open = ui.open.as_deref() == Some(&post.id);
    let unread = ui.unread.contains(&post.id);
    let meta = row![ui.mentioned.contains(&post.id).then(|| heading("@you", T::Caption, Tone::Normal, true).color(tokens().color(C::Mention))),
        w::label(author(board, &post.author), T::Caption, Tone::Muted),
        w::label(if post.replies.is_empty() { "no replies".to_owned() } else { replies(post.replies.len()) }, T::Caption, Tone::Faint),
        clock(post.replies.last().map_or(post.created, |r| r.created)).map(|clock| w::label(clock, T::Caption, Tone::Faint))]
        .spacing(sp(S::S)).align_y(Alignment::Center);
    let title = heading(&post.title, T::Label, if unread { Tone::Normal } else { Tone::Muted }, unread).width(Fill);
    let chevron = icon(if open { Icon::ChevronDown } else { Icon::ChevronRight });
    let summary: E<'_> = if narrow {
        row![chevron, column![title, meta].width(Fill)].spacing(sp(S::Xs)).align_y(Alignment::Center).into()
    } else {
        let title = if open { title } else { title.wrapping(text::Wrapping::None) };
        row![chevron, container(title).clip(true).width(Fill), meta].spacing(sp(S::S)).align_y(Alignment::Center).into()
    };
    let summary = iced::widget::button(summary).width(Fill).padding([sp(S::S), sp(S::S)])
        .style(style::button(B::Row { selected: open })).on_press(Msg::TogglePost(post.id.clone()));
    if !open { return column![summary, rule(C::Line)].into(); }

    let mut thread = column![entry(ui, board, Entry::post(post), narrow)].spacing(sp(S::S));
    let first = post.replies.iter().position(|reply| ui.new_replies.contains(&reply.id));
    for (index, reply) in post.replies.iter().enumerate() {
        if first == Some(index) {
            thread = thread.push(row![rule(C::Accent), w::label(format!("{} new", ui.new_replies.len()), T::Caption, Tone::Accent), rule(C::Accent)]
                .spacing(sp(S::S)).align_y(Alignment::Center));
        }
        thread = thread.push(row![widget_rule::vertical(1).style(style::rule), entry(ui, board, Entry {
            id: &reply.id, author: &reply.author, created: reply.created, edited: reply.edited, replies: None,
        }, narrow)].spacing(sp(S::M)));
    }
    thread = thread.push(form(ui, DraftKey::Reply(post.id.clone()), false));
    let thread = container(thread).width(Fill).padding(Padding::new(sp(S::S)).left(if narrow { sp(S::S) } else { sp(S::Xl) + sp(S::Xs) }).right(sp(S::M)));
    container(column![summary, thread]).width(Fill).style(style::container(Surface::Card)).into()
}

struct Entry<'a> { id: &'a str, author: &'a str, created: i64, edited: Option<i64>, replies: Option<usize> }

impl<'a> Entry<'a> {
    fn post(post: &'a Post) -> Self { Self { id: &post.id, author: &post.author, created: post.created, edited: post.edited, replies: Some(post.replies.len()) } }
}

fn entry<'a>(ui: &'a State, board: &'a Board, entry: Entry<'a>, narrow: bool) -> E<'a> {
    let is_post = entry.replies.is_some();
    let id = entry.id;
    let editing = ui.edit.as_ref().is_some_and(|(editing, _)| editing == id);
    let confirming = ui.deleting.as_deref() == Some(id);
    let owned = entry.author == USER;
    let hint = if editing { Some(w::label("editing", T::Caption, Tone::Accent)) }
        else { entry.edited.and_then(clock).map(|clock| w::label(format!("edited {clock}"), T::Caption, Tone::Faint)) };
    let mut meta = row![heading(author(board, entry.author), T::Caption, Tone::Normal, true),
        clock(entry.created).map(|clock| w::label(clock, T::Caption, Tone::Faint)), hint, space::horizontal()]
        .spacing(sp(S::Xs)).align_y(Alignment::Center);
    let reply = || action("Reply", Msg::FocusReply(id.to_owned()));
    let edit = || action("Edit", Msg::Edit(id.to_owned()));
    let link = || action("Copy link", Msg::CopyLink(id.to_owned()));
    if !editing && !confirming {
        if is_post && narrow {
            meta = meta.push(w::icon_button(Icon::Ellipsis, "Post actions", Some(Msg::PostMenu)));
        } else {
            meta = meta.push(is_post.then(reply)).push(owned.then(edit)).push(is_post.then(link));
        }
        meta = meta.push(container(action("Delete", Msg::ConfirmDelete(id.to_owned()))).id(format!("jam-board-delete-{id}")));
    }
    let menu = (is_post && narrow && ui.post_menu).then(|| row![space::horizontal(), reply(), owned.then(edit), link()].spacing(sp(S::Xs)));
    let body = if editing { Some(form(ui, DraftKey::Edit(id.to_owned()), is_post)) }
        else { ui.prose.get(id).map(|(_, items)| {
            let mut settings = style::markdown(&tokens());
            settings.spacing = sp(S::Xs).into();
            markdown::view_with(items, settings, &Prose { user: board.label(USER) })
        }) };
    let confirm = confirming.then(|| {
        let item = entry.replies.map_or_else(|| "reply".to_owned(), |count| format!("post and its {}", replies(count)));
        let message = w::label(format!("Delete this {item}? It can't be undone."), T::Label, Tone::Normal).width(Fill);
        container(row![message, action("Keep", Msg::Keep), button(w::plain("Delete", T::Caption), B::Danger, Msg::Delete(id.to_owned()))]
            .spacing(sp(S::Xs)).align_y(Alignment::Center)).padding([sp(S::Xs), sp(S::S)]).style(|theme| {
                let t = theme::for_theme(theme);
                let mut paint = style::container(Surface::ErrorBox)(theme);
                paint.background = Some(t.color(C::RemovedBg).into());
                paint.border.color = t.color(C::Danger).scale_alpha(t.alpha(AlphaRole::Muted));
                paint
            })
    });
    column![meta, menu, body, confirm].spacing(sp(S::Xs)).width(Fill).into()
}

fn clock(at: i64) -> Option<String> {
    let mut time = format_clock(at)?;
    time.truncate(time.len() - ":00".len());
    Some(time)
}

fn author(board: &Board, id: &str) -> String { if id == USER { "@you".to_owned() } else { format!("@{}", board.label(id)) } }
fn replies(count: usize) -> String { format!("{count} {}", if count == 1 { "reply" } else { "replies" }) }
fn action<'a>(label: &'static str, msg: Msg) -> E<'a> { button(w::label(label, T::Caption, Tone::Muted), B::Ghost, msg) }

pub(super) fn form(ui: &State, key: DraftKey, title: bool) -> E<'_> {
    let draft = ui.draft(&key);
    let reply = matches!(key, DraftKey::Reply(_));
    let editing = matches!(key, DraftKey::Edit(_));
    let title_input = title.then(|| {
        let title_key = key.clone();
        let input = text_input("Title (shown when collapsed)", &draft.title).id(key.id(true))
            .on_input(move |title| Msg::DraftTitle(title_key.clone(), title))
            .style(style::input).size(text_size(T::Body)).font(tokens().font(T::Body))
            .padding(Padding::new(sp(S::S)).right(text_size(T::Caption) * 5.0));
        let count = container(w::label(format!("{}/{TITLE_MAX}", draft.title.chars().count()), T::Caption, Tone::Faint))
            .padding(sp(S::S)).align_x(Alignment::End).width(Fill);
        stack![input, count]
    });
    let edit_key = key.clone();
    let submit = Msg::Submit(key.clone());
    let editor = text_editor(&draft.body).id(key.id(false))
        .placeholder(if reply { "Reply… Markdown, @mention  Ctrl+Enter sends" } else { "Markdown. Use @name to mention someone." })
        .on_action(move |action| Msg::DraftBody(edit_key.clone(), action))
        .key_binding(move |press| match press.key.as_ref() {
            Key::Named(Named::Enter) if press.modifiers.control() => Some(text_editor::Binding::Custom(submit.clone())),
            Key::Named(Named::Escape) => None,
            _ => text_editor::Binding::from_key_press(press),
        })
        .min_height(if reply { text_size(T::Body) + sp(S::S) * 2.0 } else { sp(S::Xl) * 4.0 })
        .max_height(sp(S::Xl) * 8.0).style(style::editor).size(text_size(T::Body)).font(tokens().font(T::Body));
    let ready = draft.ready(&key, title).then_some(Msg::Submit(key));
    let bytes = || w::label(format!("{} B of 8 KB", draft.bytes), T::Caption, if draft.bytes > CONTENT_MAX { Tone::Danger } else { Tone::Faint });
    if reply {
        return column![(draft.bytes > CONTENT_MAX).then(bytes), row![editor, w::text_button("Reply", B::Secondary, ready)]
            .spacing(sp(S::S)).align_y(Alignment::End)].into();
    }
    let actions = row![bytes(), space::horizontal(), action("Cancel", if editing { Msg::CancelEdit } else { Msg::CloseCompose }),
        w::text_button(if editing { "Save" } else { "Post  Ctrl ↵" }, B::Primary, ready)].spacing(sp(S::Xs)).align_y(Alignment::Center);
    column![title_input, editor, actions].spacing(sp(S::S)).width(Length::Fill).into()
}

struct Prose<'a> { user: &'a str }

impl<'a> markdown::Viewer<'a, Msg> for Prose<'a> {
    fn on_link_click(uri: markdown::Uri) -> Msg { Msg::Link(uri) }

    fn paragraph(&self, settings: markdown::Settings, text: &markdown::Text) -> E<'a> {
        let spans = mention_spans(text.spans(settings.style), self.user, tokens().color(C::Mention));
        rich_text(spans).size(settings.text_size).line_height(text::LineHeight::Relative(theme::line(LineRole::Prose)))
            .on_link_click(Msg::Link).into()
    }
}

type Span = text::Span<'static, markdown::Uri>;

fn mention_spans(spans: Arc<[Span]>, user: &str, color: iced::Color) -> Arc<[Span]> {
    let prose = |span: &Span| span.highlight.is_none() && span.link.is_none();
    let mentions = |span: &Span| prose(span) && span.text.contains('@');
    if !spans.iter().any(mentions) { return spans; }
    let mut styled = Vec::with_capacity(spans.len());
    // Markdown emits literal brackets as separate text events, even inside an @label.
    for run in spans.chunk_by(|a, b| prose(a) && prose(b) && a.font == b.font && a.color == b.color
        && a.size == b.size && a.line_height == b.line_height && a.underline == b.underline && a.strikethrough == b.strikethrough) {
        if !run.iter().any(mentions) { styled.extend_from_slice(run); continue; }
        let base = &run[0];
        let text: Cow<'_, str> = if run.len() == 1 { Cow::Borrowed(&base.text) }
            else { Cow::Owned(run.iter().map(|span| &*span.text).collect()) };
        let mut end = 0;
        for range in omgui_jam::board::mention_ranges(&text) {
            if range.start > end { styled.push(Span { text: text[end..range.start].to_owned().into(), ..base.clone() }); }
            let at_name = &text[range.start..range.end];
            end = range.end;
            let mention = if &at_name[1..] == user { "@you" } else { at_name };
            styled.push(Span { text: mention.to_owned().into(), color: Some(color), ..base.clone() });
        }
        if end == 0 { styled.extend_from_slice(run); }
        else if end < text.len() { styled.push(Span { text: text[end..].to_owned().into(), ..base.clone() }); }
    }
    Arc::from(styled)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn highlights_whole_board_mentions_across_markdown_span_boundaries() {
        let source = "@impl[2], **@uart/impl[1]**, @rtl-lead.fix and `@code[9]`.";
        let Some(markdown::Item::Paragraph(paragraph)) = markdown::parse(source).next() else { panic!("expected a paragraph"); };
        let t = tokens();
        let color = t.color(C::Mention);
        let styled = mention_spans(paragraph.spans(style::markdown(&t).style), USER, color);
        assert_eq!(styled.iter().filter(|span| span.color == Some(color)).map(|span| &*span.text).collect::<Vec<_>>(),
            ["@impl[2]", "@uart/impl[1]", "@rtl-lead.fix"]);
    }
}
