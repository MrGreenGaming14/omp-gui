//! Journal-backed jam boards and their immutable projections.

mod store;
#[cfg(test)]
mod tests;

pub use store::Boards;

pub use crate::{MAIN, USER};
use omgui_core::{Dom, ElementKind as K, Node, attr};
use std::collections::{HashMap, HashSet};

pub const TITLE_MAX: usize = 100;
pub const CONTENT_MAX: usize = 8 * 1024;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum AutoState { Working, Idle, Waiting, Done, Error }

impl AutoState {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::Working => "working", Self::Idle => "idle", Self::Waiting => "waiting on input",
            Self::Done => "done", Self::Error => "error",
        }
    }

    fn parse(text: &str) -> Option<Self> {
        [Self::Working, Self::Idle, Self::Waiting, Self::Done, Self::Error].into_iter().find(|state| state.as_str() == text)
    }
}

#[derive(Clone, Debug, PartialEq)]
pub struct Member {
    pub id: String, pub label: String, pub status: Option<String>, pub state: Option<AutoState>, pub updated: i64,
    pub node: Option<String>, pub run: Option<String>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Channel { pub name: String, pub members: Option<Vec<String>>, pub created: i64, pub origin: Option<String> }

#[derive(Clone, Debug, PartialEq)]
pub struct Reply { pub id: String, pub author: String, pub content: String, pub mentions: Vec<String>, pub created: i64, pub edited: Option<i64> }

#[derive(Clone, Debug, PartialEq)]
pub struct Post {
    pub id: String,
    pub channel: String,
    pub author: String,
    pub title: String,
    pub content: String,
    pub mentions: Vec<String>,
    pub created: i64,
    pub edited: Option<i64>,
    pub replies: Vec<Reply>,
}

#[derive(Clone, Debug, PartialEq)]
pub struct RunEntry { pub id: String, pub graph: String, pub record: String, pub layout: Option<String>, pub created: i64 }

/// Immutable snapshot of one board.
#[derive(Debug)]
pub struct Board {
    pub root: String,
    pub members: Vec<Member>,
    pub channels: Vec<Channel>,
    pub posts: Vec<Post>,
    pub runs: Vec<RunEntry>,
    pub approved: Vec<String>,
    pub permissions: Option<String>,
    read: HashMap<String, HashSet<String>>,
}

impl Board {
    pub fn member(&self, id: &str) -> Option<&Member> { self.members.iter().find(|member| member.id == id) }
    pub fn by_label(&self, label: &str) -> Option<&Member> { self.members.iter().find(|member| member.label == label) }
    pub fn label<'a>(&'a self, id: &'a str) -> &'a str { self.member(id).map_or(id, |member| &member.label) }

    pub fn live_run(&self) -> Option<&RunEntry> {
        #[derive(serde::Deserialize)]
        struct Status { status: crate::run::RunStatus }

        self.runs.iter().rev().find(|run| serde_json::from_str::<Status>(&run.record).is_ok_and(|record| {
            matches!(record.status, crate::run::RunStatus::Running | crate::run::RunStatus::Paused)
        }))
    }

    pub fn can_see(&self, viewer: &str, channel: &str) -> bool {
        self.channels.iter().any(|c| c.name == channel && c.visible(viewer))
    }

    pub fn channels_for(&self, viewer: &str) -> Vec<&Channel> {
        self.channels.iter().filter(|channel| channel.visible(viewer)).collect()
    }

    pub fn post(&self, id: &str) -> Option<&Post> {
        match id.as_bytes().first()? {
            b'p' => self.posts.iter().find(|post| post.id == id),
            b'r' => self.posts.iter().find(|post| post.replies.iter().any(|reply| reply.id == id)),
            _ => None,
        }
    }

    pub fn titles(&self, viewer: &str, channel: Option<&str>, since: Option<i64>) -> Vec<TitleRow> {
        let label = self.label(viewer);
        self.posts.iter().rev().filter(|p| channel.is_none_or(|c| p.channel == c) && since.is_none_or(|at| p.created >= at)
            && self.can_see(viewer, &p.channel)).map(|p| TitleRow {
            id: p.id.clone(), channel: p.channel.clone(), author: self.label(&p.author).to_owned(), title: p.title.clone(),
            replies: p.replies.len(), last_reply: p.replies.last().map(|r| r.created), created: p.created,
            unread: self.is_unread(viewer, &p.id, &p.author) || p.replies.iter().any(|r| self.is_unread(viewer, &r.id, &r.author)),
            mentions_me: names(&p.mentions, label) || p.replies.iter().any(|r| names(&r.mentions, label)),
        }).collect()
    }

    pub fn read(&self, viewer: &str, ids: &[String]) -> Vec<&Post> {
        let mut seen = HashSet::new();
        ids.iter().filter_map(|id| self.post(id))
            .filter(|p| self.can_see(viewer, &p.channel) && seen.insert(&p.id))
            .collect()
    }

    pub fn unread(&self, viewer: &str) -> Vec<Unread> {
        let label = self.label(viewer);
        let mut out = Vec::new();
        for p in self.posts.iter().filter(|p| self.can_see(viewer, &p.channel)) {
            if self.is_unread(viewer, &p.id, &p.author) {
                out.push((number(&p.id), Unread { post: p.id.clone(), reply: None, channel: p.channel.clone(), title: p.title.clone(),
                    author: self.label(&p.author).to_owned(), mentions_me: names(&p.mentions, label), created: p.created }));
            }
            for r in p.replies.iter().filter(|r| self.is_unread(viewer, &r.id, &r.author)) {
                out.push((number(&r.id), Unread { post: p.id.clone(), reply: Some(r.id.clone()), channel: p.channel.clone(), title: p.title.clone(),
                    author: self.label(&r.author).to_owned(), mentions_me: names(&r.mentions, label), created: r.created }));
            }
        }
        out.sort_unstable_by_key(|(id, row)| (row.created, *id));
        out.into_iter().map(|(_, row)| row).collect()
    }

    /// Test a known post or reply's read state. The caller must check channel visibility.
    pub fn is_unread(&self, viewer: &str, id: &str, author: &str) -> bool {
        viewer != author && !self.read.get(viewer).is_some_and(|read| read.contains(id))
    }

    fn project(dom: &Dom, root: &Node) -> Self {
        let mut out = Self { root: field(root, attr::ID).to_owned(), members: vec![], channels: vec![], posts: vec![], runs: vec![],
            approved: strings(root, attr::APPROVED).map(str::to_owned).collect(),
            permissions: root.str_attr(attr::PERMISSIONS).map(str::to_owned), read: HashMap::new() };
        let mut posts = Vec::new();
        for node in dom.children(root.id) {
            match node.kind {
                K::Member => {
                    let id = field(node, attr::SESSION);
                    if let Some(read) = node.attr(attr::READ) {
                        out.read.insert(id.to_owned(), read.str_items().map(str::to_owned).collect());
                    }
                    out.members.push(Member { id: id.to_owned(), label: field(node, attr::NAME).to_owned(),
                        status: node.str_attr(attr::STATUS).map(str::to_owned), state: node.str_attr(attr::STATE).and_then(AutoState::parse),
                        node: node.str_attr(attr::NODE).map(str::to_owned), run: node.str_attr(attr::RUN).map(str::to_owned),
                        updated: created(node) });
                }
                K::Channel => {
                    let name = field(node, attr::NAME);
                    out.channels.push(Channel { name: name.to_owned(), members: node.attr(attr::MEMBERS)
                        .map(|members| members.str_items().map(str::to_owned).collect()), created: created(node),
                        origin: node.str_attr(attr::ORIGIN).map(str::to_owned) });
                    posts.extend(dom.children_of_kind(node.id, K::Post).map(|post| (post, name)));
                }
                K::Run => out.runs.push(RunEntry { id: field(node, attr::ID).to_owned(), graph: field(node, attr::NAME).to_owned(),
                    record: node.str_attr(attr::RECORD).unwrap_or_default().to_owned(),
                    layout: node.str_attr(attr::LAYOUT).map(str::to_owned), created: created(node) }),
                _ => {}
            }
        }
        posts.sort_unstable_by_key(|(post, _)| (created(post), post.id));
        out.posts = posts.into_iter().map(|(p, channel)| Post {
            id: field(p, attr::ID).to_owned(), channel: channel.to_owned(), author: field(p, attr::BY).to_owned(), title: field(p, attr::TITLE).to_owned(),
            content: p.text.clone(), mentions: strings(p, attr::MENTIONS).map(str::to_owned).collect(), created: created(p), edited: p.int_attr(attr::EDITED),
            replies: dom.children_of_kind(p.id, K::Reply).map(|r| Reply {
                id: field(r, attr::ID).to_owned(), author: field(r, attr::BY).to_owned(), content: r.text.clone(),
                mentions: strings(r, attr::MENTIONS).map(str::to_owned).collect(), created: created(r), edited: r.int_attr(attr::EDITED),
            }).collect(),
        }).collect();
        out
    }
}

impl Channel {
    fn visible(&self, viewer: &str) -> bool { viewer == USER || self.members.as_ref().is_none_or(|members| names(members, viewer)) }
}

#[derive(Clone, Debug, PartialEq)]
pub struct TitleRow {
    pub id: String, pub channel: String, pub author: String, pub title: String, pub replies: usize, pub last_reply: Option<i64>,
    pub created: i64, pub unread: bool, pub mentions_me: bool,
}

#[derive(Clone, Debug, PartialEq)]
pub struct Unread {
    pub post: String, pub reply: Option<String>, pub channel: String, pub title: String, pub author: String, pub mentions_me: bool, pub created: i64,
}

#[derive(Clone, Debug, PartialEq)]
pub enum Event {
    Created { root: String },
    Joined { root: String, member: String },
    Posted { root: String, post: String, channel: String, author: String, mentions: Vec<String> },
    Replied { root: String, post: String, reply: String, channel: String, author: String, post_author: String, mentions: Vec<String> },
    Edited { root: String, post: String, reply: Option<String> },
    Deleted { root: String, post: String, reply: Option<String> },
    Channel { root: String, name: String, by: String, added: Vec<String> },
    Status { root: String, member: String },
    Run { root: String, run: String },
    Approved { root: String },
    Permissions { root: String },
}

impl Event {
    pub fn root(&self) -> &str {
        match self {
            Self::Created { root } | Self::Joined { root, .. } | Self::Posted { root, .. } | Self::Replied { root, .. }
            | Self::Edited { root, .. } | Self::Deleted { root, .. } | Self::Channel { root, .. } | Self::Status { root, .. }
            | Self::Run { root, .. } | Self::Approved { root } | Self::Permissions { root } => root,
        }
    }
}

pub fn mentions(text: &str) -> Vec<String> {
    let mut labels = Vec::new();
    add_mentions(text, &mut labels);
    labels
}

fn add_mentions(text: &str, labels: &mut Vec<String>) {
    for range in mention_ranges(text) {
        let label = &text[range.start + 1..range.end];
        if !names(labels, label) { labels.push(label.to_owned()); }
    }
}

/// Byte ranges for every mention token, including the leading `@`.
pub fn mention_ranges(text: &str) -> impl Iterator<Item = std::ops::Range<usize>> + '_ {
    let mut end = 0;
    text.match_indices('@').filter_map(move |(at, _)| {
        if at < end || text[..at].chars().next_back().is_some_and(|ch| ch.is_alphanumeric() || matches!(ch, '_' | '@')) {
            return None;
        }
        let rest = &text[at + 1..];
        let mut brackets = 0;
        let mut len = 0;
        for byte in rest.bytes().take_while(|b| label_byte(*b)) {
            match byte {
                b'[' => brackets += 1,
                b']' if brackets == 0 => break,
                b']' => brackets -= 1,
                _ => {}
            }
            len += 1;
        }
        end = at + 1 + len;
        let len = rest[..len].trim_end_matches('.').len();
        (len > 0).then_some(at..at + 1 + len)
    })
}

fn label_byte(byte: u8) -> bool {
    byte.is_ascii_alphanumeric() || matches!(byte, b'.' | b'_' | b'/' | b'[' | b']' | b'@' | b'-')
}

fn names(list: &[String], name: &str) -> bool { list.iter().any(|item| item == name) }
fn field<'a>(node: &'a Node, name: &str) -> &'a str { node.str_attr(name).expect("required board field") }
fn strings<'a>(node: &'a Node, name: &str) -> impl Iterator<Item = &'a str> + Clone {
    node.attr(name).and_then(omgui_core::Value::as_list).unwrap_or_default().iter().filter_map(omgui_core::Value::as_str)
}
fn created(node: &Node) -> i64 { node.int_attr(attr::CREATED).unwrap_or(node.created) }
fn number(id: &str) -> Option<u64> { id.get(1..)?.parse().ok() }
