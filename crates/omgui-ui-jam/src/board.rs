mod channels;
mod members;
mod thread;

use std::{collections::{HashMap, HashSet}, hash::{BuildHasher, BuildHasherDefault, DefaultHasher}};

use iced::{Alignment, Element, Fill, Length, Padding, Task};
use iced::widget::{button as widget_button, column, container, keyed_column, markdown, operation, row, rule as widget_rule, scrollable, svg, text_editor};
use omgui_jam::{MAIN, USER, board::{Board, CONTENT_MAX, Channel, Post, TITLE_MAX}};
use omgui_ui_core::{app::{App, FeatureMsg, Message}, shell};
use omgui_ui_kit::{icons::{self, Icon}, style::{self, ButtonKind as B, Surface, Tone}, theme::{self, ColorRole as C, SpaceRole as S, TextRole as T, sp, tokens}, widgets as w};

use super::{active_root, current, current_mut, refresh};

const NARROW: f32 = 600.0;
const MEMBER_RAIL: f32 = 900.0;

type E<'a> = Element<'a, Msg>;

#[derive(Default)]
pub(crate) struct State {
    channel: String,
    unread_only: bool,
    mentions_only: bool,
    author: Option<String>,
    open: Option<String>,
    new_replies: Vec<String>,
    unread: HashSet<String>,
    counts: HashMap<String, Counts>,
    mentioned: HashSet<String>,
    members_open: bool,
    member: Option<String>,
    channel_picker: bool,
    creating: Option<NewChannel>,
    post_menu: bool,
    deleting: Option<String>,
    composing: bool,
    edit: Option<(String, Draft)>,
    posts: HashMap<String, Draft>,
    replies: HashMap<String, Draft>,
    empty: Draft,
    prose: HashMap<String, (u64, Vec<markdown::Item>)>,
}

#[derive(Clone, Copy, Default)]
struct Counts { unread: usize, mentions: usize }

#[derive(Default)]
struct NewChannel { name: String, members: HashSet<String> }

#[derive(Default)]
struct Draft { title: String, body: text_editor::Content, bytes: usize, has_body: bool }

impl Draft {
    fn from_text(title: &str, content: &str) -> Self {
        Self { title: title.to_owned(), body: text_editor::Content::with_text(content), bytes: content.len(), has_body: !content.trim().is_empty() }
    }
    fn change(&mut self, action: text_editor::Action) {
        let changed = matches!(action, text_editor::Action::Edit(_));
        self.body.perform(action);
        if changed {
            let body = self.body.text();
            self.bytes = body.len();
            self.has_body = !body.trim().is_empty();
        }
    }
    fn ready(&self, key: &DraftKey, title: bool) -> bool {
        self.bytes <= CONTENT_MAX && (!title || !self.title.trim().is_empty()) && (!matches!(key, DraftKey::Reply(_)) || self.has_body)
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) enum DraftKey { Post(String), Reply(String), Edit(String) }

impl DraftKey {
    fn id(&self, title: bool) -> String {
        let (form, id) = match self { Self::Post(id) => ("post", id), Self::Reply(id) => ("reply", id), Self::Edit(id) => ("edit", id) };
        format!("jam-board-{form}-{id}-{}", if title { "title" } else { "body" })
    }
}

impl State {
    pub(crate) fn refresh(&mut self, board: &Board) {
        self.unread.clear();
        self.counts.clear();
        self.mentioned.clear();
        let user = board.label(USER);
        for post in &board.posts {
            let mentioned = post.mentions.iter().chain(post.replies.iter().flat_map(|r| &r.mentions)).any(|label| label == user);
            if mentioned { self.mentioned.insert(post.id.clone()); }
            if unread_items(board, post).next().is_some() {
                self.unread.insert(post.id.clone());
                let counts = match self.counts.get_mut(&post.channel) {
                    Some(counts) => counts,
                    None => self.counts.entry(post.channel.clone()).or_default(),
                };
                counts.unread += 1;
                counts.mentions += usize::from(mentioned);
            }
        }
        if let Some(post) = self.open.as_deref().and_then(|id| board.post(id)) {
            self.new_replies.retain(|id| post.replies.iter().any(|reply| &reply.id == id));
            self.cache_thread(post);
        } else if self.open.is_some() { self.close_thread(); }
    }

    fn channel(&self) -> &str { if self.channel.is_empty() { MAIN } else { &self.channel } }
    fn counts(&self, channel: &str) -> Counts { self.counts.get(channel).copied().unwrap_or_default() }
    pub(crate) fn unread_count(&self) -> usize { self.unread.len() }
    fn close_thread(&mut self) {
        self.open = None;
        self.new_replies.clear();
        self.post_menu = false;
        self.edit = None;
        self.deleting = None;
    }
    fn choose_channel(&mut self, name: String) {
        self.channel_picker = false;
        if self.channel() != name {
            self.channel = name;
            self.composing = false;
            self.member = None;
            self.close_thread();
        }
    }
    fn cache_thread(&mut self, post: &Post) {
        let keys = BuildHasherDefault::<DefaultHasher>::default();
        for (id, content) in std::iter::once((&post.id, &post.content)).chain(post.replies.iter().map(|r| (&r.id, &r.content))) {
            let digest = keys.hash_one(content);
            if !self.prose.get(id).is_some_and(|(prior, _)| *prior == digest) {
                self.prose.insert(id.clone(), (digest, markdown::parse(content).collect()));
            }
        }
    }
    fn draft(&self, key: &DraftKey) -> &Draft {
        match key {
            DraftKey::Post(channel) => self.posts.get(channel),
            DraftKey::Reply(post) => self.replies.get(post),
            DraftKey::Edit(id) => self.edit.as_ref().filter(|(editing, _)| editing == id).map(|(_, draft)| draft),
        }.unwrap_or(&self.empty)
    }
    fn draft_mut(&mut self, key: DraftKey) -> Option<&mut Draft> {
        match key {
            DraftKey::Post(channel) if self.composing && channel == self.channel() => Some(self.posts.entry(channel).or_default()),
            DraftKey::Reply(post) if self.open.as_deref() == Some(&post) => Some(self.replies.entry(post).or_default()),
            DraftKey::Edit(id) => self.edit.as_mut().filter(|(editing, _)| *editing == id).map(|(_, draft)| draft),
            _ => None,
        }
    }
    fn escape(&mut self) {
        if self.channel_picker { self.channel_picker = false; }
        else if self.member.take().is_some() { }
        else if self.post_menu { self.post_menu = false; }
        else if self.deleting.take().is_some() { }
        else if self.creating.take().is_some() { }
        else if self.edit.take().is_some() { }
        else if self.composing { self.composing = false; }
        else { self.close_thread(); }
    }
}

#[derive(Clone, Debug)]
pub(crate) enum Msg {
    Channel(String), ChannelPicker, NewChannel, ChannelName(String), ChannelMember(String), CreateChannel, CancelChannel,
    Unread, Mentions, MarkChannelRead, MarkAllRead, Author(String), ClearAuthor,
    ToggleMembers, Member(String), Session(String), Node { run: Option<String>, path: String }, Mention(String),
    NewPost, CloseCompose, OpenPost(String), TogglePost(String), PostMenu, FocusReply(String),
    DraftTitle(DraftKey, String), DraftBody(DraftKey, text_editor::Action), Submit(DraftKey), SubmitFocused, SubmitIn(String, DraftKey), Escape,
    Edit(String), CancelEdit, ConfirmDelete(String), Keep, Delete(String), CopyLink(String), Link(markdown::Uri),
    ChannelOrigin(String),
}

pub(crate) fn confirming(app: &App) -> bool { current(app).is_some_and(|jam| jam.board.deleting.is_some()) }

pub(crate) fn update(app: &mut App, msg: Msg) -> Task<Message> {
    let direct = matches!(&msg, Msg::OpenPost(_));
    let Some(root) = active_root(app) else { return Task::none(); };
    let boards = app.services.boards.clone();
    let Some(jam) = current_mut(app) else { return Task::none(); };
    let Some(board) = jam.snapshot.as_deref() else { return Task::none(); };
    let ui = &mut jam.board;
    let changed = match msg {
        Msg::Channel(channel) => { ui.choose_channel(channel); return Task::none(); }
        Msg::ChannelPicker => { ui.channel_picker = !ui.channel_picker; return Task::none(); }
        Msg::NewChannel => {
            ui.channel_picker = false;
            ui.creating = Some(NewChannel::default());
            return operation::focus(channels::NAME_INPUT);
        }
        Msg::ChannelName(name) => { if let Some(draft) = &mut ui.creating { draft.name = name; } return Task::none(); }
        Msg::ChannelMember(id) => {
            if let Some(draft) = &mut ui.creating { if !draft.members.remove(&id) { draft.members.insert(id); } }
            return Task::none();
        }
        Msg::CancelChannel => { ui.creating = None; return Task::none(); }
        Msg::CreateChannel => {
            let Some(draft) = &ui.creating else { return Task::none(); };
            let name = format!("#{}", draft.name.trim().trim_start_matches('#'));
            if board.channels.iter().any(|channel| channel.name == name) {
                app.notify(format!("Jam: {name} already exists"));
                return Task::none();
            }
            let members: Vec<_> = draft.members.iter().cloned().collect();
            boards.channel(&root, USER, &name, &members).map(|_| { ui.creating = None; ui.choose_channel(name); })
        }
        Msg::Unread => { ui.unread_only = !ui.unread_only; return Task::none(); }
        Msg::Mentions => { ui.mentions_only = !ui.mentions_only; return Task::none(); }
        Msg::MarkChannelRead | Msg::MarkAllRead => {
            let all = matches!(msg, Msg::MarkAllRead);
            let ids: Vec<_> = board.posts.iter().filter(|p| (all || p.channel == ui.channel()) && ui.unread.contains(&p.id))
                .flat_map(|post| unread_items(board, post).map(|(id, _)| id.clone())).collect();
            if ids.is_empty() { return Task::none(); }
            boards.mark_read(&root, USER, &ids)
        }
        Msg::Author(author) => {
            let author = author.trim_start_matches('@');
            let id = board.member(author).or_else(|| board.by_label(author)).map_or(author, |member| &member.id);
            if !board.posts.iter().any(|post| post.author == id && post.channel == ui.channel()) {
                if let Some(post) = board.posts.iter().rev().find(|post| post.author == id) { ui.choose_channel(post.channel.clone()); }
            }
            ui.author = Some(id.to_owned());
            ui.unread_only = false;
            ui.mentions_only = false;
            if ui.open.as_deref().and_then(|id| board.post(id)).is_some_and(|post| post.author != id) { ui.close_thread(); }
            return Task::none();
        }
        Msg::ClearAuthor => { ui.author = None; return Task::none(); }
        Msg::ToggleMembers => { ui.members_open = !ui.members_open; ui.member = None; return Task::none(); }
        Msg::Member(id) => { ui.member = (ui.member.as_ref() != Some(&id)).then_some(id); return Task::none(); }
        Msg::Session(id) => { ui.member = None; return shell::open_session(app, id); }
        Msg::Node { run, path } => { ui.member = None; return super::Msg::ShowNode { run, path }.update(app); }
        Msg::ChannelOrigin(path) => {
            let run = jam.records().rfind(|run| run.loaded.top().nodes.iter().any(|node| node.id == path)
                || run.nodes.iter().any(|node| node.path == path || node.path.strip_prefix(&path).is_some_and(|rest| rest.starts_with('['))))
                .map(|run| run.id.clone());
            return super::Msg::ShowNode { run, path }.update(app);
        }
        Msg::Mention(label) => {
            ui.member = None;
            ui.composing = true;
            let channel = ui.channel().to_owned();
            let draft = ui.posts.entry(channel.clone()).or_default();
            draft.change(text_editor::Action::Edit(text_editor::Edit::Paste(std::sync::Arc::new(format!("@{label} ")))));
            return operation::focus(DraftKey::Post(channel).id(false));
        }
        Msg::NewPost => {
            ui.composing = true;
            return operation::focus(DraftKey::Post(ui.channel().to_owned()).id(true));
        }
        Msg::CloseCompose => { ui.composing = false; return Task::none(); }
        Msg::Escape => { ui.escape(); return Task::none(); }
        Msg::TogglePost(id) if ui.open.as_ref() == Some(&id) => { ui.close_thread(); return Task::none(); }
        Msg::OpenPost(id) | Msg::TogglePost(id) => {
            let Some(post) = board.post(&id) else { return Task::none(); };
            ui.choose_channel(post.channel.clone());
            ui.close_thread();
            if direct { ui.unread_only = false; ui.mentions_only = false; ui.author = None; }
            ui.open = Some(post.id.clone());
            ui.cache_thread(post);
            if !ui.unread.contains(&post.id) { return Task::none(); }
            let ids: Vec<_> = unread_items(board, post).map(|(id, reply)| {
                if reply { ui.new_replies.push(id.clone()); }
                id.clone()
            }).collect();
            boards.mark_read(&root, USER, &ids)
        }
        Msg::FocusReply(id) => { ui.post_menu = false; return operation::focus(DraftKey::Reply(id).id(false)); }
        Msg::PostMenu => { ui.post_menu = !ui.post_menu; return Task::none(); }
        Msg::DraftTitle(key, title) => {
            if let Some(draft) = ui.draft_mut(key) { draft.title = title.chars().take(TITLE_MAX).collect(); }
            return Task::none();
        }
        Msg::DraftBody(key, action) => {
            if let Some(draft) = ui.draft_mut(key) { draft.change(action); }
            return Task::none();
        }
        Msg::Edit(id) => {
            let Some(post) = board.post(&id) else { return Task::none(); };
            let is_post = post.id == id;
            let draft = if is_post && post.author == USER { Draft::from_text(&post.title, &post.content) }
            else if let Some(reply) = post.replies.iter().find(|reply| reply.id == id && reply.author == USER) { Draft::from_text("", &reply.content) }
            else { return Task::none(); };
            ui.post_menu = false;
            ui.edit = Some((id.clone(), draft));
            return operation::focus(DraftKey::Edit(id).id(is_post));
        }
        Msg::CancelEdit => { ui.edit = None; return Task::none(); }
        Msg::SubmitFocused => {
            if ui.deleting.is_some() { ui.deleting = None; return Task::none(); }
            let compose = ui.composing.then(|| DraftKey::Post(ui.channel().to_owned()));
            let edit = ui.edit.as_ref().map(|(id, _)| DraftKey::Edit(id.clone()));
            if let (Some(post), Some(edit)) = (&compose, &edit) {
                let (post, edit) = (post.clone(), edit.clone());
                return operation::is_focused(post.id(true)).map(move |composing| {
                    let key = if composing { post.clone() } else { edit.clone() };
                    Message::from(super::Msg::Board(Msg::SubmitIn(root.clone(), key)))
                });
            }
            let key = edit.or(compose).or_else(|| ui.open.clone().map(DraftKey::Reply));
            return key.map_or_else(Task::none, |key| update(app, Msg::Submit(key)));
        }
        Msg::SubmitIn(target, key) => return if target == root { update(app, Msg::Submit(key)) } else { Task::none() },
        Msg::Submit(key) => {
            let visible = match &key {
                DraftKey::Post(channel) => ui.composing && channel == ui.channel(),
                DraftKey::Reply(post) => ui.open.as_ref() == Some(post),
                DraftKey::Edit(id) => ui.edit.as_ref().is_some_and(|(editing, _)| editing == id),
            };
            if !visible { return Task::none(); }
            let draft = ui.draft(&key);
            let title = match &key { DraftKey::Post(_) => true, DraftKey::Edit(id) => board.post(id).is_some_and(|p| p.id == *id), _ => false };
            if !draft.ready(&key, title) || (ui.deleting.is_some()) { return Task::none(); }
            let content = draft.body.text();
            match key {
                DraftKey::Post(channel) => boards.post(&root, USER, Some(&channel), &draft.title, &content).map(|_| { ui.posts.remove(&channel); ui.composing = false; }),
                DraftKey::Reply(post) => boards.reply(&root, USER, &post, &content).map(|_| { ui.replies.remove(&post); }),
                DraftKey::Edit(id) => boards.edit(&root, USER, &id, title.then_some(draft.title.as_str()), Some(&content)).map(|_| { ui.edit = None; }),
            }
        }
        Msg::ConfirmDelete(id) => { ui.deleting = Some(id); ui.post_menu = false; return Task::none(); }
        Msg::Keep => { ui.deleting = None; return Task::none(); }
        Msg::Delete(id) => {
            if ui.deleting.as_deref() != Some(&id) { return Task::none(); }
            boards.delete(&root, USER, &id).map(|_| {
                ui.deleting = None;
                ui.prose.remove(&id);
                if ui.open.as_deref() == Some(&id) { ui.replies.remove(&id); ui.close_thread(); }
            })
        }
        Msg::CopyLink(id) => { ui.post_menu = false; return iced::clipboard::write(format!("jam:{root}/{id}")); }
        Msg::Link(uri) => {
            if let Some((target, id)) = uri.as_str().strip_prefix("jam:").and_then(|link| link.rsplit_once('/')) {
                if target != root { app.notify("Open the linked Jam to view this post."); return Task::none(); }
                return update(app, Msg::OpenPost(id.to_owned()));
            }
            app.open_link(uri.as_str());
            return Task::none();
        }
    };
    match changed {
        Ok(()) => refresh(app, root),
        Err(error) => app.notify(format!("Jam: {error}")),
    }
    Task::none()
}

pub(crate) fn view(app: &App, width: f32) -> Element<'_, Message> {
    let Some(jam) = current(app) else { return space_empty(); };
    let Some(board) = jam.snapshot.as_deref() else { return space_empty(); };
    let ui = &jam.board;
    let Some(channel) = board.channels.iter().find(|channel| channel.name == ui.channel()) else { return space_empty(); };
    let narrow = width < NARROW;
    let wide = width >= MEMBER_RAIL;
    let members = members::Members::new(board, channel);
    let center = channel_view(ui, board, channel, narrow);
    let body = row![(!narrow).then(|| channels::rail_view(ui, board)), center, wide.then(|| members.rail(ui))].height(Fill);
    let body: E<'_> = column![(!wide).then(|| members.strip(ui, narrow)), body].width(Fill).height(Fill).into();
    let body: E<'_> = container(body).width(Fill).height(Fill).style(style::container(Surface::Ground)).into();
    body.map(|msg| Message::from(super::Msg::Board(msg)))
}

fn space_empty() -> Element<'static, Message> { iced::widget::space::horizontal().into() }

fn unread_items<'a>(board: &'a Board, post: &'a Post) -> impl Iterator<Item = (&'a String, bool)> {
    std::iter::once((&post.id, &post.author, false)).chain(post.replies.iter().map(|reply| (&reply.id, &reply.author, true)))
        .filter(|(id, author, _)| board.is_unread(USER, id, author))
        .map(|(id, _, reply)| (id, reply))
}

fn channel_view<'a>(ui: &'a State, board: &'a Board, channel: &'a Channel, narrow: bool) -> E<'a> {
    let compose = if ui.composing { w::card(thread::form(ui, DraftKey::Post(channel.name.clone()), true)).width(Fill).into() }
        else { channels::compose_row(channel, narrow) };
    let mut posts = board.posts.iter().rev().filter(|p| p.channel == channel.name)
        .filter(|p| !ui.unread_only || ui.unread.contains(&p.id) || ui.open.as_ref() == Some(&p.id))
        .filter(|p| !ui.mentions_only || ui.mentioned.contains(&p.id))
        .filter(|p| ui.author.as_ref().is_none_or(|author| author == &p.author)).peekable();
    let empty = posts.peek().is_none().then(|| {
        let text = if ui.unread_only || ui.mentions_only || ui.author.is_some() { "No matching posts. Turn off a filter to see all.".to_owned() }
            else { format!("Nothing in {} yet. Agents post here when they plan, get blocked or finish.", channel.name) };
        container(w::label(text, T::Label, Tone::Faint)).padding(sp(S::S))
    });
    let keys = BuildHasherDefault::<DefaultHasher>::default();
    let list = keyed_column(posts.map(|p| (keys.hash_one(&p.id), thread::view(ui, board, p, narrow)))).width(Fill);
    let inset = if narrow { sp(S::S) } else { sp(S::M) };
    let author = ui.author.as_ref().map(|author| row![w::label(format!("Posts by @{}", board.label(author)), T::Label, Tone::Accent),
        w::text_button("Clear", B::Ghost, Some(Msg::ClearAuthor))].spacing(sp(S::S)).align_y(Alignment::Center));
    column![channels::header(ui, board, channel, narrow),
        ui.creating.as_ref().map(|draft| channels::create_view(draft, board)),
        container(column![author, compose].spacing(sp(S::Xs))).width(Fill).padding([sp(S::S), inset]),
        scrollable(container(column![empty, list]).padding(Padding::ZERO.left(inset).right(inset))).style(style::scrollbar).height(Fill)].width(Fill).into()
}

fn button<'a>(content: impl Into<E<'a>>, kind: B, msg: Msg) -> E<'a> {
    widget_button(content).padding([sp(S::Xs), sp(S::S)]).style(style::button(kind)).on_press(msg).into()
}

fn heading<'a>(text: impl iced::widget::text::IntoFragment<'a>, role: T, tone: Tone, bold: bool) -> iced::widget::Text<'a> {
    let label = w::label(text, role, tone);
    if bold { label.font(iced::Font { weight: iced::font::Weight::Bold, ..tokens().font(role) }) } else { label }
}

fn icon(icon: Icon) -> svg::Svg<'static> { icons::tinted(icon, T::Caption, Tone::Faint) }

fn rule<'a>(role: C) -> widget_rule::Rule<'a> {
    widget_rule::horizontal(1).style(move |theme| widget_rule::Style { color: theme::for_theme(theme).color(role), ..style::rule(theme) })
}

fn rail<'a>(body: impl Into<E<'a>>, width: f32, right: bool) -> E<'a> {
    let line = widget_rule::vertical(1).style(style::rule);
    let body = container(body).width(Length::Fixed(width)).height(Fill).style(style::container(Surface::Side));
    if right { row![line, body].into() } else { row![body, line].into() }
}
