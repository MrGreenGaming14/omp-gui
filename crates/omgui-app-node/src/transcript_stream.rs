//! Only the visible transcript needs a patch subscription. Never forward raw journal
//! patches: tool inputs, decisions and private harness records need full projection.
use omgui_bus::{Event, Policy, SessionWriter, Subscription};
use omgui_core::{Attrs, Dom, ElementKind, MessageKind, MessageStatus, NodeId, Op, Role, attr};
use serde::Serialize;

// The change feed retains a bounded replay window. Oversized edits use a snapshot.
const MAX_DELTA_BYTES: usize = 8192;

#[derive(Serialize)]
pub(super) struct Delta {
    pub session: String,
    stream: String,
    from: u64,
    to: u64,
    id: String,
    role: &'static str,
    text: String,
}

pub(super) struct Stream {
    pub session: String,
    token: String,
    subscription: Subscription,
    seq: u64,
    offset: u64,
    tail_turn: Option<NodeId>,
    message: Option<Message>,
}

struct Message {
    node: NodeId,
    role: &'static str,
    // project_message omits whitespace-only rows. Retain their prefix until the
    // first visible character, but stream whitespace normally after that.
    prefix: Option<String>,
}

impl Message {
    fn new(node: NodeId, attrs: &Attrs, text: &str) -> Option<Self> {
        if attrs.get(attr::ROLE)?.as_str()? != Role::Assistant.as_str()
            || attrs.get(attr::STATUS)?.as_str()? != MessageStatus::Streaming.as_str()
        {
            return None;
        }
        let thinking = attrs.get(attr::KIND).and_then(|v| v.as_str()) == Some(MessageKind::Thinking.as_str());
        let prefix = if text.trim().is_empty() {
            if text.len() > MAX_DELTA_BYTES { return None; }
            Some(text.to_owned())
        } else { None };
        Some(Self { node, role: if thinking { "reasoning" } else { "assistant" }, prefix })
    }
}

impl Stream {
    pub fn start(writer: &SessionWriter) -> (Dom, Self) {
        // Snapshot and subscription share a single writer lock. No append can
        // fall between the initial transcript and its first delta.
        let (dom, subscription) = writer.subscribe(Policy::every_patch(256));
        let root = dom.root();
        let turn = root.and_then(|root| dom.children_of_kind(root.id, ElementKind::Turn).last())
            .filter(|turn| turn.is_open_turn());
        let tail_turn = turn.filter(|turn| root.and_then(|r| r.children.last()) == Some(&turn.id)).map(|t| t.id);
        let message = turn.and_then(|turn| {
            let last = dom.children_of_kind(turn.id, ElementKind::Message).last()?;
            let message = Message::new(last.id, &last.attrs, &last.text)?;
            // An unseen row may only be inserted at the end, never reordered.
            if message.prefix.is_some() && (tail_turn.is_none() || turn.children.last() != Some(&last.id)) { return None; }
            Some(message)
        });
        let stream = Self {
            session: writer.session().as_str().to_owned(), token: omgui_util::text::random_hex(12),
            subscription, seq: dom.seq(), offset: 0, tail_turn, message,
        };
        (dom, stream)
    }

    pub fn token(&self) -> String { self.token.clone() }

    // Consume exactly the patches covered by the app observer's journal event.
    // A gap, correction, status or structural change invalidates the entire batch.
    pub fn advance(&mut self, after: Option<u64>, through: u64) -> Result<Option<Delta>, ()> {
        // A Chat snapshot can overtake all or part of a journal batch. Even
        // a text-only suffix can't prove what changed before that snapshot.
        if after != Some(self.seq) || through <= self.seq { return Err(()); }
        let mut text = String::new();
        while self.seq < through {
            let Some(Event::Patch(patch)) = self.subscription.try_recv() else { return Err(()); };
            if patch.seq != self.seq + 1 { return Err(()); }
            self.seq = patch.seq;
            let fragment = match &patch.op {
                Op::Insert { parent, index: None, kind: ElementKind::Message, attrs, text: initial }
                    if Some(*parent) == self.tail_turn && text.is_empty() => {
                    self.message = Some(Message::new(patch.node, attrs, "").ok_or(())?);
                    initial
                }
                Op::Append { text } if self.message.as_ref().is_some_and(|m| m.node == patch.node) => text,
                _ => return Err(()),
            };
            if text.len() + fragment.len() > MAX_DELTA_BYTES { return Err(()); }
            text.push_str(fragment);
        }
        let message = self.message.as_mut().ok_or(())?;
        if let Some(mut prefix) = message.prefix.take() {
            if prefix.len() + text.len() > MAX_DELTA_BYTES { return Err(()); }
            if !prefix.is_empty() {
                prefix.push_str(&text);
                text = prefix;
            }
            if text.trim().is_empty() {
                message.prefix = Some(text);
                return Ok(None);
            }
        }
        let from = self.offset;
        self.offset += 1;
        Ok(Some(Delta {
            session: self.session.clone(), stream: self.token.clone(), from, to: self.offset,
            id: message.node.to_string(), role: message.role, text,
        }))
    }
}
