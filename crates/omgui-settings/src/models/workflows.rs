use std::fmt::Display;
use std::ops::Range;
use std::path::PathBuf;

use omgui_util::error::{Context, Error, Result};
use omgui_util::fs::{self, Snapshot};

use super::config::OmpConfig;
use super::files::{OmpFiles, SettingsValidator, invalid, read_optional};
use super::selector::{Selector, validate_role_name};

const START: &str = "<!-- omp-gui:workflow ";
const START_PREFIX: &str = "<!-- omp-gui:workflow";
const END: &str = "<!-- /omp-gui:workflow -->";
const END_PREFIX: &str = "<!-- /omp-gui:workflow";
const WHEN: &str = "When the active model role is `";
const ALLOWED: &str = "- Allowed agents: ";
const DISALLOWED: &str = "- Disallowed agents: ";
const FIELD: &str = "<!-- omgui:workflow-field -->";
const NOTES_FIELD: &str = "<!-- omgui:workflow-notes -->";
// Markers written before the rename; existing RULES.md files may still hold them.
const LEGACY_FIELD: &str = "<!-- loa:workflow-field -->";
const LEGACY_NOTES_FIELD: &str = "<!-- loa:workflow-notes -->";

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct ManagedFields { pub description: String, pub routing: Vec<RoutingNote>, pub steps: Vec<String>, pub blocks: Vec<RuleBlock> }

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RoutingNote { pub agent: String, pub note: String }

#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RuleBlock { pub heading: String, pub text: String }

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Workflow { pub role: String, pub models: Vec<Selector>, pub rules: Rules }

#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Rules {
    Managed { name: String, allowed: Vec<String>, disallowed: Vec<String>, notes: String, fields: ManagedFields },
    External { text: String },
    HandWritten { text: String },
    None,
}

#[derive(Clone, Debug)]
pub struct WorkflowSnapshot { config: Snapshot, rules: Snapshot }

impl WorkflowSnapshot {
    pub fn files(&self) -> [&Snapshot; 2] {
        [&self.config, &self.rules]
    }
}

#[derive(Clone, Debug)]
pub struct WorkflowFiles { pub config: PathBuf, pub rules: PathBuf }

struct Block { role: String, span: Range<usize>, rules: Rules }
struct Parsed { blocks: Vec<Block>, crlf: bool }

fn malformed(reason: impl Display) -> Error { invalid("RULES.md", reason) }

pub fn role_for(name: &str) -> Result<String> {
    let mut role = String::new();
    let mut gap = false;
    for c in name.trim().chars() {
        if c.is_ascii_alphanumeric() || c == '_' || c == '-' {
            if gap && !role.is_empty() { role.push('_'); }
            gap = false;
            role.push(c.to_ascii_uppercase());
        } else { gap = true; }
    }
    let role = role.trim_matches('_').to_owned();
    validate_role_name(&role).map_err(|_| invalid("workflow name", "must contain letters or digits"))?;
    Ok(role)
}

fn heading(line: &str) -> Option<(usize, &str)> {
    let level = line.bytes().take_while(|b| *b == b'#').count();
    if (1..=6).contains(&level) && line.as_bytes().get(level) == Some(&b' ') {
        Some((level, line[level + 1..].trim()))
    } else { None }
}

fn backticked(line: &str) -> Vec<String> {
    line.split_once(". ").map_or(line, |(a, _)| a).split('`').skip(1).step_by(2).map(str::to_owned).collect()
}

fn structured_tail(lines: &[(usize, &str)]) -> Option<(String, ManagedFields)> {
    let boundary = |line| matches!(line, FIELD | NOTES_FIELD | LEGACY_FIELD | LEGACY_NOTES_FIELD);
    let first = lines.iter().position(|(_, line)| boundary(*line)).unwrap_or(lines.len());
    let mut notes = lines[..first].iter().map(|(_, line)| *line).collect::<Vec<_>>().join("\n").trim_matches('\n').to_owned();
    let mut fields = ManagedFields::default();
    let mut i = first;
    while i < lines.len() {
        if matches!(lines[i].1, NOTES_FIELD | LEGACY_NOTES_FIELD) {
            if !notes.is_empty() || lines.get(i + 1)?.1 != "### Notes" || lines.get(i + 2)?.1 != "" { return None; }
            notes = lines[i + 3..].iter().map(|(_, line)| *line).collect::<Vec<_>>().join("\n");
            break;
        }
        let end = (i + 1..lines.len()).find(|&j| boundary(lines[j].1)).unwrap_or(lines.len());
        let section = &lines[i + 1..end];
        let heading = section.first()?.1.strip_prefix("### ")?;
        if section.get(1)?.1 != "" { return None; }
        let content_lines = &section[2..];
        let content_lines = if end < lines.len() && content_lines.last().is_some_and(|(_, line)| line.is_empty()) {
            &content_lines[..content_lines.len() - 1]
        } else { content_lines };
        let content = content_lines.iter().map(|(_, line)| *line).collect::<Vec<_>>().join("\n");
        let content = content.as_str();
        match heading {
            "When to use" if fields.description.is_empty() => fields.description = content.to_owned(),
            "Routing" if fields.routing.is_empty() => {
                for line in content.lines() {
                    let (agent, note) = line.strip_prefix("- `")?.split_once("`: ")?;
                    fields.routing.push(RoutingNote { agent: agent.to_owned(), note: note.to_owned() });
                }
            }
            "Steps" if fields.steps.is_empty() => {
                for (index, line) in content.lines().enumerate() {
                    fields.steps.push(line.strip_prefix(&format!("{}. ", index + 1))?.to_owned());
                }
            }
            "When to use" | "Routing" | "Steps" => return None,
            _ => fields.blocks.push(RuleBlock { heading: heading.to_owned(), text: content.to_owned() }),
        }
        i = end;
    }
    Some((notes, fields))
}

fn parse(text: &str) -> Result<Parsed> {
    let crlf = text.find('\n').is_some_and(|i| text[..i].ends_with('\r'));
    let mut lines = Vec::new();
    let mut offset = 0;
    for raw in text.split_inclusive('\n') {
        lines.push((offset, raw.trim_end_matches(['\r', '\n'])));
        offset += raw.len();
    }
    let mut blocks: Vec<Block> = Vec::new();
    let mut i = 0;
    while i < lines.len() {
        let (start, line) = lines[i];
        let trimmed = line.trim();
        if trimmed.starts_with(END_PREFIX) { return Err(malformed(format!("line {} has an unmatched workflow end marker", i + 1))); }
        if trimmed.starts_with(START_PREFIX) {
            let role = trimmed.strip_prefix(START).and_then(|s| s.strip_suffix("-->"))
                .map(str::trim).filter(|s| !s.is_empty() && !s.contains(char::is_whitespace))
                .ok_or_else(|| malformed(format!("line {} has a malformed workflow start marker", i + 1)))?;
            let mut close = None;
            for (j, (_, line)) in lines.iter().enumerate().skip(i + 1) {
                let t = line.trim();
                if t.starts_with(START_PREFIX) { return Err(malformed("nested workflow start marker")); }
                if t.starts_with(END_PREFIX) {
                    if t != END { return Err(malformed("malformed workflow end marker")); }
                    close = Some(j); break;
                }
            }
            let close = close.ok_or_else(|| malformed("workflow start marker has no end marker"))?;
            let body = &lines[i + 1..close];
            let when = body.iter().position(|(_, line)| line.starts_with(WHEN));
            if let Some((named, _)) = when.and_then(|i| body[i].1[WHEN.len()..].split_once('`'))
                && named != role
            {
                return Err(malformed(format!("workflow marker `{role}` does not match its role line")));
            }
            let span = start..lines[close].0 + lines[close].1.len();
            let body_start = lines.get(i + 1).map_or(lines[close].0, |(offset, _)| *offset);
            let external = || Rules::External { text: text[body_start..lines[close].0].to_owned() };
            let candidate = when.and_then(|when| {
                let name = body.iter().find_map(|(_, l)| l.strip_prefix("## "))
                    .and_then(|s| s.trim().strip_suffix(" Mode")).unwrap_or(role).trim().to_owned();
                let (mut allowed, mut disallowed) = (Vec::new(), Vec::new());
                let mut n = when + 1;
                if body.get(n).is_some_and(|(_, line)| line.is_empty()) { n += 1; }
                loop {
                    match body.get(n).map(|(_, l)| *l) {
                        Some(l) if l.starts_with(ALLOWED) => allowed = backticked(l),
                        Some(l) if l.starts_with(DISALLOWED) => disallowed = backticked(l),
                        _ => break,
                    }
                    n += 1;
                }
                let (notes, fields) = structured_tail(&body[n..])?;
                Some(Rules::Managed { name, allowed, disallowed, notes, fields })
            });
            let rules = candidate.filter(|rules| {
                render(role, rules, false).is_ok_and(|rendered| rendered == text[span.clone()].replace("\r\n", "\n"))
            }).unwrap_or_else(external);
            blocks.push(Block { role: role.to_owned(), span, rules });
            i = close + 1;
            continue;
        }
        if let Some((level, title)) = heading(line)
            && let Some(_name) = title.strip_suffix(" Mode")
        {
            let mut end = i + 1;
            while end < lines.len() {
                let t = lines[end].1.trim();
                if t.starts_with(START_PREFIX) || t.starts_with(END_PREFIX) || heading(lines[end].1).is_some_and(|(l, _)| l <= level) { break; }
                end += 1;
            }
            let role = lines[i + 1..end].iter().find_map(|(_, l)| {
                let tail = l.split_once(WHEN)?.1;
                Some(tail.split_once('`')?.0)
            });
            if let Some(role) = role {
                let finish = lines.get(end).map_or(text.len(), |(p, _)| *p);
                blocks.push(Block { role: role.to_owned(), span: start..finish, rules: Rules::HandWritten { text: text[start..finish].to_owned() } });
            }
            i = end;
            continue;
        }
        i += 1;
    }
    for (i, block) in blocks.iter().enumerate() {
        if blocks[..i].iter().any(|b| b.role.eq_ignore_ascii_case(&block.role)) {
            return Err(malformed(format!("the role `{}` is defined more than once", block.role)));
        }
    }
    Ok(Parsed { blocks, crlf })
}

fn render(role: &str, rules: &Rules, crlf: bool) -> Result<String> {
    match rules {
        Rules::None => Ok(String::new()),
        Rules::HandWritten { text } => {
            if text.contains("omp-gui:workflow") { return Err(invalid("rules", "hand-written rules must not contain workflow markers")); }
            let lf = text.replace("\r\n", "\n");
            Ok(if crlf { lf.replace('\n', "\r\n") } else { lf })
        }
        Rules::External { .. } => Err(invalid("rules", "external rules must retain their existing markers")),
        Rules::Managed { name, allowed, disallowed, notes, fields } => {
            if name.trim().is_empty() || name.trim() != name || name.contains(['\n', '\r', '`']) { return Err(invalid("workflow name", "must be one line without backticks")); }
            if allowed.iter().chain(disallowed).any(|a| a.trim().is_empty() || a.contains(['\n', '\r', '`'])) { return Err(invalid("agents", "invalid agent name")); }
            let has_workflow_marker = |s: &str| s.lines().map(str::trim_start).any(|line| line.starts_with(START_PREFIX) || line.starts_with(END_PREFIX));
            let valid_text = |s: &str| !has_workflow_marker(s) && !s.lines().any(|line| matches!(line, FIELD | NOTES_FIELD | LEGACY_FIELD | LEGACY_NOTES_FIELD));
            if has_workflow_marker(notes) || !valid_text(&fields.description)
                || fields.blocks.iter().any(|b| !valid_text(&b.text))
                || fields.steps.iter().any(|s| s.is_empty() || s.contains(['\n', '\r']) || !valid_text(s))
                || fields.routing.iter().enumerate().any(|(index, r)| {
                    !allowed.contains(&r.agent) || r.note.is_empty() || r.note.contains(['\n', '\r']) || !valid_text(&r.note)
                        || fields.routing[..index].iter().any(|other| other.agent == r.agent)
                })
                || fields.blocks.iter().any(|b| b.heading.is_empty() || b.heading.trim() != b.heading || b.heading.contains(['\n', '\r']) || matches!(b.heading.as_str(), "When to use" | "Routing" | "Steps"))
            {
                return Err(invalid("workflow fields", "invalid field text, routing agent, or block heading"));
            }
            let mut out = format!("{START}{role} -->\n## {name} Mode\n\n{WHEN}{role}`, operate in {name} Mode.\n");
            for (label, rule, agents) in [(ALLOWED, "Route work only to these agents.", allowed), (DISALLOWED, "Never route work to these agents.", disallowed)] {
                if !agents.is_empty() {
                    if out.ends_with("Mode.\n") { out.push('\n'); }
                    let list = agents.iter().map(|a| format!("`{a}`")).collect::<Vec<_>>().join(", ");
                    out.push_str(&format!("{label}{list}. {rule}\n"));
                }
            }
            let notes = notes.replace("\r\n", "\n");
            let notes = notes.trim_matches('\n');
            let marked_notes = notes.lines().any(|line| matches!(line, FIELD | NOTES_FIELD | LEGACY_FIELD | LEGACY_NOTES_FIELD))
                || [ALLOWED, DISALLOWED].iter().any(|prefix| notes.starts_with(*prefix));
            if !notes.is_empty() && !marked_notes { out.push('\n'); out.push_str(notes); out.push('\n'); }
            let mut section = |heading: &str, content: &str| {
                out.push_str(&format!("\n{FIELD}\n### {heading}\n\n"));
                out.push_str(content);
                out.push('\n');
            };
            if !fields.description.is_empty() { section("When to use", &fields.description.replace("\r\n", "\n")); }
            if !fields.routing.is_empty() {
                let routing = fields.routing.iter().map(|r| format!("- `{}`: {}", r.agent, r.note)).collect::<Vec<_>>().join("\n");
                section("Routing", &routing);
            }
            if !fields.steps.is_empty() {
                let steps = fields.steps.iter().enumerate().map(|(i, step)| format!("{}. {step}", i + 1)).collect::<Vec<_>>().join("\n");
                section("Steps", &steps);
            }
            for block in &fields.blocks { section(&block.heading, &block.text.replace("\r\n", "\n")); }
            if marked_notes {
                out.push_str("\n");
                out.push_str(NOTES_FIELD);
                out.push_str("\n### Notes\n\n");
                out.push_str(notes);
                out.push('\n');
            }
            out.push_str(END);
            Ok(if crlf { out.replace('\n', "\r\n") } else { out })
        }
    }
}

fn check_blocks(text: &str, parsed: &Parsed, previous_role: Option<&str>, new_rules: &str, workflow: &Workflow, edited: Range<usize>) -> Result<()> {
    let after = parse(new_rules)?;
    let before = parsed.blocks.iter().filter(|b| Some(b.role.as_str()) != previous_role).map(|b| (b.role.as_str(), text[b.span.clone()].trim_end()));
    let kept = after.blocks.iter().filter(|b| b.role != workflow.role).map(|b| (b.role.as_str(), new_rules[b.span.clone()].trim_end()));
    let block = after.blocks.iter().find(|b| b.role == workflow.role);
    if matches!(workflow.rules, Rules::Managed { .. }) && !block.is_some_and(|b| matches!(b.rules, Rules::Managed { .. })) {
        return Err(invalid("workflow fields", "these fields cannot be read back as structured rules"));
    }
    let span = block.map(|b| b.span.clone());
    if !before.eq(kept) || span.unwrap_or(edited.start..edited.start) != edited {
        return Err(invalid("rules", "the edit would change other sections of RULES.md: keep the section's heading level"));
    }
    Ok(())
}

impl WorkflowFiles {
    pub fn new(files: &OmpFiles) -> Self { Self { config: files.config(), rules: files.agent_dir.join("RULES.md") } }

    pub fn load(&self) -> Result<(Vec<Workflow>, WorkflowSnapshot)> {
        let rules = Snapshot::load(&self.rules).with_context(|| self.rules.display())?;
        let parsed = parse(rules.text()?)?;
        let (roles, config) = OmpConfig::load_roles_snapshot(&self.config)?;
        let workflows = roles.into_iter().map(|assignment| {
            let rules = parsed.blocks.iter().find(|b| b.role == assignment.role).map_or(Rules::None, |b| b.rules.clone());
            Workflow { role: assignment.role, models: assignment.candidates, rules }
        }).collect();
        Ok((workflows, WorkflowSnapshot { config, rules }))
    }

    fn check_snapshot(&self, snapshot: &WorkflowSnapshot) -> Result<()> {
        if snapshot.config.path() != self.config || snapshot.rules.path() != self.rules { return Err(invalid("snapshot", "snapshot belongs to different workflow files")); }
        snapshot.config.ensure_current()?;
        snapshot.rules.ensure_current()
    }

    pub async fn save(&self, workflow: &Workflow, previous_role: Option<&str>, snapshot: &WorkflowSnapshot, validator: &dyn SettingsValidator) -> Result<()> {
        self.check_snapshot(snapshot)?;
        validate_role_name(&workflow.role)?;
        if workflow.role.eq_ignore_ascii_case("default") { return Err(invalid("role", "`default` is reserved")); }
        let text = std::str::from_utf8(snapshot.rules.contents().unwrap_or_default()).map_err(|e| invalid("RULES.md", e.to_string()))?;
        let parsed = parse(text)?;
        let mut config = OmpConfig::from_snapshot(&snapshot.config)?;
        self.check_snapshot(snapshot)?;
        let old = previous_role.map(|role| config.model_role(role)).transpose()?.flatten();
        if previous_role.is_some() && old.is_none() { return Err(invalid("role", "workflow role no longer exists")); }
        if previous_role != Some(workflow.role.as_str()) {
            if config.model_roles()?.iter().any(|r| Some(r.role.as_str()) != previous_role && r.role.eq_ignore_ascii_case(&workflow.role)) || parsed.blocks.iter().any(|b| Some(b.role.as_str()) != previous_role && b.role.eq_ignore_ascii_case(&workflow.role)) {
                return Err(invalid("role", "role already exists (case insensitive)"));
            }
        }
        let existing = previous_role.and_then(|r| parsed.blocks.iter().find(|b| b.role == r));
        if let Some(block) = existing {
            if std::mem::discriminant(&block.rules) != std::mem::discriminant(&workflow.rules) { return Err(invalid("rules", "cannot convert between managed and hand-written sections")); }
        }
        let eol = if parsed.crlf { "\r\n" } else { "\n" };
        let mut replacement = if let Rules::External { text: body } = &workflow.rules {
            let block = existing.ok_or_else(|| invalid("rules", "external rules must retain their existing marker"))?;
            if previous_role != Some(workflow.role.as_str()) {
                return Err(invalid("role", "an externally edited workflow cannot be renamed"));
            }
            let original = &text[block.span.clone()];
            if block.rules == workflow.rules {
                original.to_owned()
            } else {
                if body.lines().any(|line| {
                    let line = line.trim_start();
                    line.starts_with(START_PREFIX) || line.starts_with(END_PREFIX)
                }) {
                    return Err(invalid("rules", "the raw text must not contain workflow markers"));
                }
                let start = original.find('\n').ok_or_else(|| malformed("workflow marker has no body"))? + 1;
                let end = original.rfind('\n').ok_or_else(|| malformed("workflow marker has no end"))? + 1;
                let boundary = if body.is_empty() || body.ends_with('\n') { "" }
                    else if original[..start].ends_with("\r\n") { "\r\n" } else { "\n" };
                format!("{}{body}{boundary}{}", &original[..start], &original[end..])
            }
        } else if let Some(block) = existing
            && matches!(workflow.rules, Rules::Managed { .. })
            && previous_role == Some(workflow.role.as_str())
            && block.rules == workflow.rules
        {
            text[block.span.clone()].to_owned()
        } else {
            render(&workflow.role, &workflow.rules, parsed.crlf)?
        };
        if matches!(workflow.rules, Rules::HandWritten { .. }) {
            if let Some(previous) = previous_role && previous != workflow.role {
                replacement = replacement.replace(&format!("`{previous}`"), &format!("`{}`", workflow.role));
            }
            if !replacement.ends_with('\n') && existing.is_none_or(|block| block.span.end < text.len()) { replacement.push_str(eol); }
            let checked = parse(&replacement)?;
            if checked.blocks.len() != 1 || checked.blocks[0].role != workflow.role || checked.blocks[0].span != (0..replacement.len()) { return Err(invalid("rules", "hand-written text must remain one mode section naming its role")); }
        }
        let (start, new_rules) = if let Some(block) = existing {
            (block.span.start, format!("{}{}{}", &text[..block.span.start], replacement, &text[block.span.end..]))
        } else if replacement.is_empty() { (text.len(), text.to_owned()) } else {
            let mut out = text.to_owned();
            if !out.is_empty() { if !out.ends_with('\n') { out.push_str(eol); } out.push_str(eol); }
            let start = out.len();
            out.push_str(&replacement);
            if !out.ends_with('\n') { out.push_str(eol); }
            (start, out)
        };
        check_blocks(text, &parsed, previous_role, &new_rules, workflow, start..start + replacement.len())?;
        let candidates = match previous_role {
            None if workflow.models.is_empty() => config.model_role("default")?.ok_or_else(|| invalid("modelRoles", "there is no default role to copy"))?.candidates,
            _ => workflow.models.clone(),
        };
        if previous_role != Some(workflow.role.as_str()) || old.as_ref().is_some_and(|r| r.candidates != candidates) {
            config.set_model_role(&workflow.role, &candidates)?;
            if let Some(previous) = previous_role && previous != workflow.role { config.clear_model_role(previous)?; }
        }
        self.commit(config, snapshot, &new_rules, validator).await
    }

    pub async fn delete(&self, role: &str, snapshot: &WorkflowSnapshot, validator: &dyn SettingsValidator) -> Result<()> {
        self.check_snapshot(snapshot)?;
        if role.eq_ignore_ascii_case("default") { return Err(invalid("role", "`default` is reserved")); }
        let text = std::str::from_utf8(snapshot.rules.contents().unwrap_or_default()).map_err(|e| invalid("RULES.md", e.to_string()))?;
        let parsed = parse(text)?;
        let mut config = OmpConfig::from_snapshot(&snapshot.config)?;
        self.check_snapshot(snapshot)?;
        if config.model_role(role)?.is_none() { return Err(invalid("role", "workflow role does not exist")); }
        config.clear_model_role(role)?;
        let new_rules = if let Some(block) = parsed.blocks.iter().find(|b| b.role == role) {
            let (mut start, mut end) = (block.span.start, block.span.end);
            if matches!(block.rules, Rules::Managed { .. }) {
                if text[end..].starts_with("\r\n") { end += 2; } else if text[end..].starts_with('\n') { end += 1; }
                let before = &text[..start];
                let len = if before.ends_with("\r\n") { 2 } else { usize::from(before.ends_with('\n')) };
                if len > 0 && before[..before.len() - len].ends_with('\n') { start -= len; }
            }
            format!("{}{}", &text[..start], &text[end..])
        } else { text.to_owned() };
        self.commit(config, snapshot, &new_rules, validator).await
    }

    async fn commit(&self, mut config: OmpConfig, snapshot: &WorkflowSnapshot, new_rules: &str, validator: &dyn SettingsValidator) -> Result<()> {
        self.check_snapshot(snapshot)?;
        let edited = config.is_edited();
        if edited { config.validate(validator).await?; self.check_snapshot(snapshot)?; config.save()?; }
        if snapshot.rules.contents().unwrap_or_default() == new_rules.as_bytes() { return Ok(()); }
        let mut rules_snapshot = snapshot.rules.clone();
        if let Err(err) = rules_snapshot.save_checked(new_rules.as_bytes()) {
            if !edited { return Err(err); }
            match read_optional(&self.config) {
                Ok(current) if current.as_deref() == Some(config.text()) => {
                    let restored = match snapshot.config.contents() {
                        Some(bytes) => fs::write_atomic(&self.config, bytes, None),
                        None => std::fs::remove_file(&self.config),
                    };
                    return match restored { Ok(()) => Err(err), Err(e) => Err(invalid("workflow", format!("writing RULES.md failed ({err}); restoring config.yml failed ({e})"))) };
                }
                _ => return Err(invalid("workflow", format!("writing RULES.md failed ({err}); config.yml changed afterwards and was not restored"))),
            }
        }
        Ok(())
    }
}

#[cfg(test)]
mod tests;
