use iced::widget::{Column, Text, column, row, scrollable, text, text_editor};
use iced::{Alignment, Element, Fill, FillPortion};
use omgui_p2p::{AgentDecision, AgentDelivery, ClientSubmission, DeliveryBody, NodeId, ReportBody, RunPhase, RunState};
use omgui_trust::Action;
use omgui_util::time::{format_iso_ms, now_ms};
use std::fmt::Write as _;

use crate::app::App;
use crate::kit::style::{ButtonKind as B, Tone};
use crate::kit::text::format_bytes;
use crate::kit::theme::{SpaceRole as S, TextRole as T, sp, text_size};
use crate::kit::widgets::{card, field, label, row_button, text_button};

use super::{AttachmentKind, Conversation, Msg};
use super::poll::{DecisionState, Watch};

pub(super) fn conversation<'a>(app: &App, c: &'a Conversation) -> Element<'a, Msg> {
    let peer = super::super::name(app, &c.peer.to_string());
    let title = column![
        label("Personal agent", T::Title, Tone::Normal),
        line(format!("{peer} · {}", c.peer)),
    ].spacing(sp(S::Xs)).width(Fill);
    let header = row![title, action("Refresh", B::Secondary, Some(Msg::Refresh)), action("Close", B::Ghost, Some(Msg::Close))]
        .spacing(sp(S::S)).align_y(Alignment::Center);
    let connectivity = match (c.live_rights(), &c.connection_error) {
        (Some(rights), _) => line(format!("Connected · {}", super::super::panel::agent_rights(|action| rights.contains(action)))),
        (None, Some(error)) => warning(format!("Not connected · {error}")),
        (None, None) if c.rights.is_some() => line("Checking the connection · earlier rights are not current"),
        (None, None) => line("Checking the personal agent…"),
    };
    let sidebar = column![composer(c), request_list(c)].spacing(sp(S::M)).width(FillPortion(2)).height(Fill);
    let content = scrollable(selected(app, c)).height(Fill);
    let panes = row![sidebar, card(content).width(FillPortion(3)).height(Fill)].spacing(sp(S::M)).height(Fill);
    column![header, connectivity, panes].spacing(sp(S::S)).padding([sp(S::L), sp(S::Xl)]).height(Fill).into()
}

fn composer(c: &Conversation) -> Element<'_, Msg> {
    let editor = text_editor(&c.draft).placeholder("Describe your request").min_height(3.0 * text_size(T::Body))
        .max_height(8.0 * text_size(T::Body)).size(text_size(T::Body)).padding(sp(S::S));
    let editor = if c.queuing { editor } else { editor.on_action(Msg::Edit) };
    let has_text = c.draft.lines().any(|line| !line.text.trim().is_empty());
    let tools = row![
        action("Attach portable file…", B::Secondary, c.can_attach(AttachmentKind::Portable).then_some(Msg::Attach(AttachmentKind::Portable))),
        action("Attach owner-only file…", B::Secondary, c.can_attach(AttachmentKind::SourceOnly).then_some(Msg::Attach(AttachmentKind::SourceOnly))),
        action(if c.queuing { "Saving locally…" } else { "Submit request" }, B::Primary, (c.can_queue() && has_text).then_some(Msg::Submit)),
    ].spacing(sp(S::S)).wrap();
    let files = c.attachments.iter().enumerate().map(|(index, path)| {
        let name = path.file_name().unwrap_or(path.as_os_str()).to_string_lossy();
        row![body(name), action("Remove", B::Ghost, (!c.queuing).then_some(Msg::RemoveAttachment(index)))].align_y(Alignment::Center).into()
    });
    let hint = if c.live_rights().is_some() && !c.has(Action::Submit) {
        "This connection does not grant Submit requests."
    } else if c.source.is_some() {
        "Only this device may use the exact selected file, and only as an opted-in runner. The agent keeps a reference, never the file bytes. The runner may publish a derived summary. If the file changes, attach it in a new request."
    } else if c.live_rights().is_none() {
        "Requests are stored here; delivery waits for a live Submit requests grant."
    } else {
        "Portable attachments are snapshotted locally before delivery (up to 4, 16 MiB each)."
    };
    let source = c.source.as_ref().map(|path| {
        let name = path.file_name().unwrap_or(path.as_os_str()).to_string_lossy();
        row![body(format!("Owner-only · {name}")), action("Remove", B::Ghost, (!c.queuing && !c.chooser).then_some(Msg::RemoveSource))].align_y(Alignment::Center)
    });
    let content = column![heading("Request"), editor].extend(files).push(source).push(tools).push(line(hint))
        .push(c.local_error.as_deref().map(warning)).spacing(sp(S::S));
    card(content).width(Fill).into()
}

fn request_list(c: &Conversation) -> Element<'_, Msg> {
    let items = c.requests.iter().rev().map(|request| {
        let selected = c.selected.as_deref() == Some(&request.submission_id);
        let title = preview(&request.text);
        let status = match (request.run_id.is_some(), request.source_only) {
            (true, true) => "Reference accepted by personal agent",
            (true, false) => "Accepted by mesh",
            (false, _) => "Queued on this device",
        };
        row_button(column![body(title), line(status)].width(Fill), selected, Msg::Select(request.submission_id.clone()))
    });
    let list = column![].extend(items).push(c.requests.is_empty().then(|| line("No requests on this device yet."))).spacing(sp(S::Xs));
    card(column![heading("Requests"), scrollable(list).height(Fill)].spacing(sp(S::S))).width(Fill).height(Fill).into()
}

fn selected<'a>(app: &App, c: &'a Conversation) -> Column<'a, Msg> {
    let Some(request) = c.selected() else { return column![line("Select a request to see its run and results.")]; };
    let mut detail = column![heading("Selected request"), body(request.text.as_str())].spacing(sp(S::M)).width(Fill);
    if request.source_only {
        detail = detail.push(source_access(c, request));
    } else if let Some(input) = request.input.as_ref() {
        detail = detail.push(line(format!("Input checkpoint · {}", digest(input))));
    }
    let Some(run) = request.run_id.as_deref() else { return detail.push(queued(c, request)); };
    if request.source_only {
        detail = detail.push(body(format!("Reference accepted by personal agent · run {run}")));
    } else {
        detail = detail.push(body(format!("Accepted by mesh · run {run}")));
        if request.input.is_some() { detail = detail.push(line("1 verified mesh copy of attachments at acceptance")); }
    }
    if c.live_rights().is_some() && !c.has(Action::Read) {
        return detail.push(line("This connection does not grant Read updates. The receipt stays on this device."));
    }
    let Some(watch) = c.watches.get(run) else {
        return detail.push(line(if c.live_rights().is_some() { "Waiting for run status…" } else { "Connect to check run status." }));
    };
    if let Some(problem) = watch.problem.as_deref() { detail = detail.push(warning(problem)); }
    let live = c.has(Action::Read) && watch.current();
    if let Some(state) = &watch.state { detail = detail.push(status(app, state, live)); }
    else if watch.problem.is_none() { detail = detail.push(line("Waiting for the first confirmed run status…")); }
    if let Some(state) = watch.state.as_ref().filter(|s| s.phase() == RunPhase::Completed) {
        detail = detail.push(results(c, run, watch, state));
    }
    if !watch.events.is_empty() {
        detail = detail.push(heading(if live { "Run updates" } else { "Previously confirmed run updates" }))
            .extend(watch.events.iter().filter_map(|event| timeline(c, run, watch, event)));
    }
    detail
}

fn source_access<'a>(c: &'a Conversation, request: &'a ClientSubmission) -> Element<'a, Msg> {
    let id = &request.submission_id;
    let mut info = column![
        heading("Owner-only file"),
        line("File bytes stay on this device. The personal agent retains only a reference. A changed file requires a new request."),
        request.input.as_ref().map(|pin| line(format!("Source SHA-256 · {}", digest(pin)))),
        request.run_id.as_ref().map(|_| line(format!("Submission ID · {id}"))),
    ].spacing(sp(S::Xs));
    info = if matches!(c.source_access, Some(Ok(true))) {
        info.push(body("Local source access revoked. The request and any past results remain."))
    } else if c.revoking_source.as_deref() == Some(id) {
        info.push(line("Revoking local source access…"))
    } else if c.confirm_source_revocation.as_deref() == Some(id) {
        info.push(line("This blocks future access to this pinned file for this submission. It does not cancel the request or remove past results."))
            .push(row![
                action("Confirm source revocation", B::Danger, Some(Msg::RevokeSource(id.clone()))),
                action("Cancel", B::Ghost, Some(Msg::ConfirmSourceRevocation(None))),
            ].spacing(sp(S::S)).wrap())
    } else if let Some(Err(error)) = &c.source_access {
        info.push(warning(format!("Couldn't verify local source access: {error}")))
    } else {
        info.push(action("Revoke source access", B::Danger, c.can_revoke_source(id).then(|| Msg::ConfirmSourceRevocation(Some(id.clone())))))
    };
    if request.run_id.is_some() && matches!(c.source_access, Some(Ok(false))) {
        info = info
            .push(line("The built-in summary can share only the byte count, line-feed count and SHA-256, not the file contents."))
            .push((!c.has(Action::Run) || !c.has(Action::Submit)).then(|| line("To run here, connect with both Submit requests and Act as runner.")))
            .push(action(if c.summarizing_source.as_deref() == Some(id) { "Running file summary…" } else { "Run file summary on this device" },
                B::Primary, c.can_summarize_source(request).then(|| Msg::SummarizeSource(id.clone()))));
    }
    if let Some((_, result)) = c.source_summary.as_ref().filter(|(submission_id, _)| submission_id == id) {
        info = info.push(match result { Ok(message) => body(message.as_str()), Err(error) => warning(error.as_str()) });
    }
    card(info).width(Fill).into()
}

fn queued<'a>(c: &'a Conversation, request: &'a ClientSubmission) -> Element<'a, Msg> {
    let id = &request.submission_id;
    let delivering = c.delivering.as_deref() == Some(id);
    let error = c.failed_delivery.get(id).map(|error| warning(format!("Delivery not confirmed · {error}")));
    let status = if delivering { "Delivering request…" }
        else if !c.has(Action::Submit) { "Waiting for a connection with Submit requests." }
        else if error.is_some() && request.source_only { "Retry sends the stored reference unchanged; it never pins a new file version." }
        else if error.is_some() { "Retry uses the original request and attachments." }
        else { "Waiting to deliver the stored request." };
    card(column![
        heading("Queued on this device"),
        line(status),
        line(format!("Submission ID · {id}")),
        error,
        action("Retry delivery", B::Secondary, (c.has(Action::Submit) && !delivering).then(|| Msg::RetryDelivery(id.clone()))),
    ].spacing(sp(S::Xs))).width(Fill).into()
}

fn status(app: &App, state: &RunState, live: bool) -> Element<'static, Msg> {
    let phase = match state.phase() {
        RunPhase::Waiting => "Waiting for a runner",
        RunPhase::Assigned => "Assigned to runner",
        RunPhase::Running => "Running",
        RunPhase::Stopped if state.uncertain => "Stopped · outcome uncertain",
        RunPhase::Stopped => "Stopped",
        RunPhase::Completed => "Completed",
    };
    let title = if live { phase.to_owned() } else { format!("Last confirmed status · {phase}") };
    let runner = <&[u8; 32]>::try_from(state.runner.as_slice()).ok().and_then(|key| NodeId::from_bytes(key).ok());
    let mut bits = column![heading(title)].spacing(sp(S::Xs));
    if let Some(runner) = runner {
        let name = super::super::name(app, &runner.to_string());
        bits = bits.push(line(format!("Runner · {name} · {runner}"))).push(line(format!("Attempt · {}", state.attempt_id)));
    }
    if !state.last_step.is_empty() { bits = bits.push(body(format!("Last confirmed step · {}", state.last_step))); }
    if state.confirmed_ms > 0 { bits = bits.push(line(format!("Confirmed at · {}", timestamp(state.confirmed_ms)))); }
    if !state.reason.is_empty() { bits = bits.push(body(state.reason.clone())); }
    if state.reachable == Some(false) { bits = bits.push(warning("The runner could not be reached at the last check.")); }
    card(bits).width(Fill).into()
}

fn timeline<'a>(c: &'a Conversation, run: &'a str, watch: &'a Watch, event: &'a AgentDelivery) -> Option<Element<'a, Msg>> {
    let DeliveryBody::Report(report) = event.body.as_ref()? else { return None; };
    let header = line(format!("Update {} · attempt {}", event.cursor, event.attempt_id));
    let content = match report.body.as_ref() {
        Some(ReportBody::DecisionRequested(decision)) => approval(c, run, watch, &event.attempt_id, decision),
        Some(ReportBody::Progress(message)) => column![heading("Progress"), body(message.as_str())],
        Some(ReportBody::Result(message)) => column![heading("Result report"), body(message.as_str())],
        None => column![],
    };
    let checkpoint = report.checkpoint.as_ref().map(|checkpoint| line(format!("Checkpoint · {}", digest(&checkpoint.commit))));
    if report.body.is_none() && checkpoint.is_none() { return None; }
    Some(card(content.push(checkpoint).push(header).spacing(sp(S::Xs))).width(Fill).into())
}

fn approval<'a>(c: &'a Conversation, run: &'a str, watch: &'a Watch, attempt: &str, decision: &'a AgentDecision) -> Column<'a, Msg> {
    let id = &decision.decision_id;
    let status = match watch.decisions.get(id) {
        Some(DecisionState::Recorded(true)) => body("Approved · recorded by personal agent"),
        Some(DecisionState::Recorded(false)) => body("Denied · recorded by personal agent"),
        _ if watch.answering.as_deref() == Some(id) => line("Recording answer…"),
        Some(DecisionState::Unknown(error)) => warning(error.as_str()),
        Some(DecisionState::Inactive) => line("Closed without an answer"),
        _ if decision.expires_ms <= now_ms() => line("Expired · no recorded answer shown"),
        Some(DecisionState::Pending) if watch.state.as_ref().is_some_and(|s| s.attempt_id != attempt || matches!(s.phase(), RunPhase::Completed | RunPhase::Stopped)) => line("The requesting attempt is no longer active."),
        Some(DecisionState::Pending) if c.has(Action::Read) && watch.current() => line("Waiting for a decision"),
        _ => line("Current decision state not confirmed"),
    };
    let can_answer = c.can_decide(run, watch, attempt, decision);
    let mut card = column![
        heading("Approval request"),
        line(format!("Decision ID · {id}")),
        body(format!("Action · {}", decision.action)),
        body(format!("Destination · {}", decision.destination)),
        body(format!("Inputs · {}", decision.inputs)),
        line(format!("Expires at · {}", timestamp(decision.expires_ms))),
        status,
    ];
    if can_answer {
        let answer = |allow| Some(Msg::Answer { run: run.to_owned(), decision: id.clone(), allow });
        card = card.push(row![action("Approve", B::Primary, answer(true)), action("Deny", B::Secondary, answer(false))].spacing(sp(S::S)));
    } else if matches!(watch.decisions.get(id), Some(DecisionState::Pending)) && c.has(Action::Read) && !c.has(Action::Approve) {
        card = card.push(line("This connection does not grant Approve actions."));
    }
    card
}

fn results<'a>(c: &'a Conversation, run: &'a str, watch: &'a Watch, state: &'a RunState) -> Element<'a, Msg> {
    let mut files = column![heading("Result files"), line(format!("Result checkpoint · {}", digest(&state.checkpoint)))].spacing(sp(S::S));
    if let Ok(pin) = state.checkpoint.as_slice().try_into() {
        files = files.push(action("Repair this result…", B::Secondary, Some(Msg::RepairResult { run: run.to_owned(), pin })));
    }
    if watch.listing { files = files.push(line("Verifying result files…")); }
    if let Some(error) = watch.results_error.as_deref() {
        files = files.push(warning(format!("Results unavailable · {error}"))).push(line("Use Refresh to check again."));
    }
    if let Some(error) = watch.save_error.as_deref() { files = files.push(warning(format!("Couldn't save the result · {error}"))); }
    if let Some(items) = watch.results.as_ref() {
        files = files.push(line("Verified copy in this device's mesh storage. Download saves a separate file."));
        if items.is_empty() { files = files.push(line("No files in the verified result.")); }
        for item in items {
            let mut file = column![body(item.name.as_str()), line(format!("{} · verified", format_bytes(item.size)))].width(Fill);
            if let Some(path) = &item.saved {
                file = file.push(body(format!("Saved to {}", path.display())));
            } else {
                let name = item.name.as_str();
                let filename = watch.filename(name);
                file = file.push(line("Save as · Download will ask for a folder"))
                    .push(field("Filename", filename, move |value| Msg::Filename { run: run.to_owned(), name: name.to_owned(), value }));
                if !omgui_p2p::is_portable_filename(filename) {
                    file = file.push(warning("Choose one filename, without directories or reserved characters."));
                }
            }
            let saving = watch.saving.as_deref() == Some(&item.name);
            let available = !c.chooser && c.can_download(run, watch, &item.name);
            files = files.push(row![file, item.saved.is_none().then(|| action(if saving { "Saving…" } else { "Download" }, B::Primary,
                available.then(|| Msg::Download { run: run.to_owned(), name: item.name.clone() })))].spacing(sp(S::S)).align_y(Alignment::Center));
        }
    }
    card(files).width(Fill).into()
}

fn timestamp(ms: i64) -> String {
    let iso = format_iso_ms(ms);
    if iso.is_empty() { format!("{ms} ms since Unix epoch") } else { iso }
}

fn digest(hash: &[u8]) -> String {
    let mut hex = String::with_capacity(hash.len() * 2);
    for byte in hash { let _ = write!(&mut hex, "{byte:02x}"); }
    hex
}

fn preview(request: &str) -> String {
    let mut glyphs = request.lines().find(|line| !line.trim().is_empty()).unwrap_or(request).trim().chars();
    let mut short: String = glyphs.by_ref().take(52).collect();
    if glyphs.next().is_some() { short.push('…'); }
    short
}

fn heading<'a>(content: impl text::IntoFragment<'a>) -> Text<'a> { label(content, T::Heading, Tone::Normal) }
// Keys, paths and digests in an approval must remain readable even in a narrow split pane.
fn detail<'a>(content: impl text::IntoFragment<'a>, role: T, tone: Tone) -> Text<'a> {
    label(content, role, tone).width(Fill).wrapping(text::Wrapping::WordOrGlyph)
}
fn body<'a>(content: impl text::IntoFragment<'a>) -> Text<'a> { detail(content, T::Body, Tone::Normal) }
fn line<'a>(content: impl text::IntoFragment<'a>) -> Text<'a> { detail(content, T::Caption, Tone::Muted) }
fn warning<'a>(content: impl text::IntoFragment<'a>) -> Text<'a> { detail(content, T::Label, Tone::Danger) }
fn action(label: &'static str, kind: B, message: Option<Msg>) -> Element<'static, Msg> { text_button(label, kind, message) }
