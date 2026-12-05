use std::time::{SystemTime, UNIX_EPOCH};

use iced::widget::{column, container, row, scrollable, space};
use iced::{Alignment, Element, Fill, Length};
use omgui_jam::USER;
use omgui_jam::board::{AutoState as A, Board, Channel, Member};
use omgui_ui_kit::icons::Icon;
use omgui_ui_kit::style::{ButtonKind as B, Tone};
use omgui_ui_kit::theme::{ColorRole as C, SpaceRole as S, TextRole as T, sp, text_size};
use omgui_ui_kit::widgets as w;

use super::{Msg, State, heading, icon, rail, rule};

const GROUPS: [(A, &str, Tone); 5] = [
    (A::Error, "Error", Tone::Danger), (A::Waiting, "Waiting on input", Tone::Warn),
    (A::Working, "Working", Tone::Accent), (A::Idle, "Idle", Tone::Muted), (A::Done, "Done", Tone::Ok),
];

pub(super) struct Members<'a> {
    groups: [Vec<&'a Member>; GROUPS.len()],
    now: i64,
}

impl<'a> Members<'a> {
    pub(super) fn new(board: &'a Board, channel: &'a Channel) -> Self {
        let mut groups = std::array::from_fn(|_| Vec::new());
        for member in &board.members {
            if member.id == USER || channel.members.as_ref().is_some_and(|ids| !ids.contains(&member.id)) { continue; }
            let state = member.state.unwrap_or(A::Idle);
            let index = GROUPS.iter().position(|(kind, _, _)| *kind == state).unwrap();
            groups[index].push(member);
        }
        let now = SystemTime::now().duration_since(UNIX_EPOCH).map_or(0, |elapsed| elapsed.as_millis() as i64);
        Self { groups, now }
    }

    fn count(&self) -> usize { self.groups.iter().map(Vec::len).sum() }

    pub(super) fn rail(&self, ui: &'a State) -> Element<'a, Msg> {
        let mut content = column![w::label(format!("MEMBERS {}", self.count()), T::Caption, Tone::Faint)].spacing(sp(S::S));
        for ((_, label, tone), group) in GROUPS.into_iter().zip(&self.groups) {
            if group.is_empty() { continue; }
            content = content.push(w::label(format!("{label} {}", group.len()), T::Caption, tone));
            for &member in group {
                let open = ui.member.as_deref() == Some(&member.id);
                let summary = column![row![heading(format!("@{}", member.label), T::Label, Tone::Normal, open), space::horizontal(),
                    w::label(age(self.now, member.updated), T::Caption, Tone::Faint)].spacing(sp(S::Xs)),
                    member.status.as_deref().map(|text| w::label(text, T::Caption, Tone::Muted))];
                content = content.push(w::row_button(summary, false, Msg::Member(member.id.clone())));
                if open { content = content.push(actions(member)); }
            }
        }
        rail(scrollable(content.padding(sp(S::S))).style(omgui_ui_kit::style::scrollbar).height(Fill), text_size(T::Caption) * 19.0, true)
    }

    pub(super) fn strip(&self, ui: &'a State, narrow: bool) -> Element<'a, Msg> {
        let mut strip = row![w::label(if ui.members_open { format!("{} members   Collapse", self.count()) }
            else { format!("{}:", self.count()) }, T::Caption, Tone::Faint)].spacing(sp(S::S)).align_y(Alignment::Center);
        if !ui.members_open {
            for (state, tone, group) in [A::Working, A::Waiting, A::Error, A::Idle, A::Done].into_iter().filter_map(|state| {
                let index = GROUPS.iter().position(|(kind, _, _)| *kind == state).unwrap();
                let group = &self.groups[index];
                (!group.is_empty()).then_some((state, GROUPS[index].2, group))
            }) {
                let label = if state == A::Waiting { "waiting" } else { state.as_str() };
                strip = strip.push(w::label(format!("{} {label}", group.len()), T::Caption, tone));
            }
        }
        strip = strip.push(icon(if ui.members_open { Icon::ChevronUp } else { Icon::ChevronDown }));
        let mut content = column![w::row_button(strip, false, Msg::ToggleMembers)];
        if ui.members_open {
            let mut table = column![].width(Fill);
            for ((state, _, tone), group) in GROUPS.into_iter().zip(&self.groups) {
                for &member in group {
                    let state = w::label(state.as_str(), T::Caption, tone);
                    let status = w::label(member.status.as_deref().unwrap_or("—"), T::Caption, Tone::Muted);
                    let age = w::label(age(self.now, member.updated), T::Caption, Tone::Faint);
                    let open = ui.member.as_deref() == Some(&member.id);
                    let name = heading(format!("@{}", member.label), T::Caption, Tone::Normal, open);
                    let name = table_button(name, Msg::Member(member.id.clone()));
                    let node = member.node.as_ref().map(|path| table_button(w::label(path, T::Caption, Tone::Accent),
                        Msg::Node { run: member.run.clone(), path: path.clone() }));
                    let width = text_size(T::Caption) * 9.0;
                    let status_row: Element<'_, Msg> = if narrow {
                        column![row![container(name).width(Length::Fixed(width)), state, space::horizontal(), age].align_y(Alignment::Center),
                            row![status, space::horizontal(), node].align_y(Alignment::Center)].into()
                    } else {
                        row![container(name).width(Length::Fixed(width)), state.width(Length::Fixed(width)), status.width(Fill),
                            container(node.unwrap_or_else(|| w::label("—", T::Caption, Tone::Faint).into())).width(Length::Fixed(width)),
                            age.width(Length::Fixed(sp(S::Xl)))].spacing(sp(S::S)).align_y(Alignment::Center).into()
                    };
                    table = table.push(container(column![status_row, open.then(|| actions(member))]).padding([sp(S::Xs), sp(S::S)]))
                        .push(rule(C::Line));
                }
            }
            content = content.push(container(scrollable(table).style(omgui_ui_kit::style::scrollbar)).max_height(sp(S::Xl) * if narrow { 8.0 } else { 15.0 }));
        }
        content.push(rule(C::Line)).into()
    }
}

fn table_button<'a>(content: iced::widget::Text<'a>, msg: Msg) -> Element<'a, Msg> {
    iced::widget::button(content).padding([sp(S::Xs) / 2.0, sp(S::Xs)])
        .style(omgui_ui_kit::style::button(B::Ghost)).on_press(msg).into()
}

fn actions(member: &Member) -> Element<'_, Msg> {
    row![(!member.id.starts_with("program:")).then(|| w::text_button("Open session", B::Secondary, Some(Msg::Session(member.id.clone())))),
        member.node.as_ref().map(|path| w::text_button("Show in graph", B::Secondary,
            Some(Msg::Node { run: member.run.clone(), path: path.clone() }))),
        w::text_button("Mention", B::Secondary, Some(Msg::Mention(member.label.clone())))].spacing(sp(S::Xs)).wrap().into()
}

fn age(now: i64, updated: i64) -> String {
    let seconds = now.saturating_sub(updated).max(0) / 1000;
    match seconds {
        0..=4 => "now".into(), 5..=59 => format!("{seconds}s"), 60..=3599 => format!("{}m", seconds / 60),
        3600..=86399 => format!("{}h", seconds / 3600), _ => format!("{}d", seconds / 86400),
    }
}
