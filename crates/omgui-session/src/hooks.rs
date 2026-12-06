use super::{append_context, turn_transcript};
use omgui_contracts::Summarize;
use omgui_contracts::harness::SessionConfig;
use omgui_core::{Dom, Draft, ElementKind, MessageStatus, NodeId, PatchSink, Role, Value, attr};
use omgui_util::error::Result;
use omgui_settings::models::agents::split_front_matter;
use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

pub const ADVISOR: &str = "advisor";
/// The model role for the app's own side calls: advisor notes, compaction, prompt predictions.
pub const SMALL_MODEL: &str = "@smol";
/// The reply the prediction prompt asks for when the model has no confident guess.
const NO_PREDICTION: &str = "NO_PREDICTION";
/// How much of the conversation's end, in bytes, a prediction sees; it stops at the turn that crosses it.
const PREDICTION_CONTEXT: usize = 16_000;
/// The end of each message a prediction keeps, in bytes: long replies end with what the user answers.
const PREDICTION_MESSAGE: usize = 4_000;
/// Longer replies ramble; they are not a message the user would type.
const PREDICTION_MAX_CHARS: usize = 500;
/// Most alternatives one request asks for and the composer offers, as in omp.
const PREDICTION_CHOICES: usize = 4;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Rule {
    pub name: String,
    pub path: PathBuf,
    pub description: Option<String>,
    pub always: bool,
    pub body: String,
}

pub fn discover_rules(cwd: &Path, home: &Path) -> Vec<Rule> {
    let mut rules = BTreeMap::new();
    for dir in [home.join(".omp/agent/rules"), cwd.join(".omp/rules")] {
        let Ok(entries) = std::fs::read_dir(&dir) else { continue };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.extension().is_none_or(|e| e != "md") {
                continue;
            }
            let Ok(text) = std::fs::read_to_string(&path) else { continue };
            let name = path.file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_default();
            rules.insert(name.clone(), parse_rule(name, path, &text));
        }
    }
    rules.into_values().collect()
}

fn parse_rule(name: String, path: PathBuf, text: &str) -> Rule {
    let Ok(split) = split_front_matter(text) else {
        return Rule { name, path, description: None, always: true, body: text.trim().to_owned() };
    };
    let (mut description, mut always) = (None, false);
    for (key, value) in split.front.lines().filter_map(|l| l.split_once(':')) {
        let value = value.trim().trim_matches(['"', '\'']).trim();
        match key.trim() {
            "description" if !value.is_empty() => description = Some(value.to_owned()),
            "alwaysApply" => always = value == "true",
            _ => {}
        }
    }
    Rule { name, path, description, always, body: split.body.trim().to_owned() }
}

pub fn rules_context(rules: &[Rule]) -> Option<String> {
    if rules.is_empty() {
        return None;
    }
    let mut out = String::from("Rules for this project. Follow them.\n");
    for rule in rules.iter().filter(|r| r.always) {
        out.push_str(&format!("\n## Rule: {}\n{}\n", rule.name, rule.body));
    }
    let listed: Vec<_> = rules.iter().filter(|r| !r.always).collect();
    if !listed.is_empty() {
        out.push_str("\nRules to read when they apply:\n");
        for rule in listed {
            let what = rule.description.as_deref().unwrap_or("no description");
            out.push_str(&format!("- {}: {what} ({})\n", rule.name, rule.path.display()));
        }
    }
    Some(out)
}

#[derive(Debug, Default)]
pub struct TurnHooks {
    rules: Option<String>,
    note: Option<String>,
}

impl TurnHooks {
    pub fn start(config: &mut SessionConfig, rules: Option<String>) -> Self {
        if let Some(rules) = &rules {
            append_context(config, rules);
        }
        Self { rules, note: None }
    }

    pub fn resumed(rules: Option<String>) -> Self {
        Self { rules, note: None }
    }

    /// Context blocks for the next turn: changed project rules, then the advisor's note.
    pub fn before_turn(&mut self, rules: Option<String>) -> Vec<String> {
        let mut out = Vec::new();
        if rules != self.rules {
            out.push(match &rules {
                Some(rules) => format!("[The project rules changed]\n{rules}"),
                None => "[The project rules were removed]".to_owned(),
            });
            self.rules = rules;
        }
        if let Some(note) = self.note.take() {
            out.push(format!("[Advisor note on your last turn]\n{note}"));
        }
        out
    }

    pub fn advise(&mut self, note: String) {
        self.note = Some(note);
    }

    pub fn rules(&self) -> Option<&str> {
        self.rules.as_deref()
    }
}

#[derive(Clone)]
pub struct Advisor {
    model: Summarize,
}

impl Advisor {
    pub fn new(model: Summarize) -> Self {
        Self { model }
    }

    pub async fn review(&self, dom: &Dom, turn: NodeId, rules: Option<&str>) -> Result<Option<String>> {
        let mut prompt = String::from(
            "You are the advisor of a coding agent. Check the agent's last turn against the project rules and \
             the user's request: broken rules, bugs, missed parts of the request, risky actions, wrong \
             assumptions. If you find a problem, write a short note to the agent (at most five sentences) that \
             names it and says what to do. Only if there is no problem at all, answer with the single word OK.\n",
        );
        if let Some(root) = dom.root() {
            let (harness, model) = (root.str_attr(attr::HARNESS).unwrap_or("unknown"), root.str_attr(attr::MODEL).unwrap_or("unknown"));
            prompt.push_str(&format!(
                "\nThe agent runs on the {harness} harness with model {model}. You run elsewhere: never judge the agent's \
                 identity, harness or models by your own.\n"
            ));
        }
        if let Some(rules) = rules {
            prompt.push_str(&format!("\nProject rules:\n{}\n", rules.trim_end()));
        }
        prompt.push_str(&format!("\nThe agent's last turn:\n{}\nEnd of the turn. Now give your note to the agent, or the single word OK.\n", turn_transcript(dom, turn)));
        let answer = (self.model)(String::new(), prompt).await?;
        let note = answer.trim().trim_end_matches('.').trim();
        Ok((!note.is_empty() && !note.eq_ignore_ascii_case("OK")).then(|| answer.trim().to_owned()))
    }
}

pub fn record_note(sink: &dyn PatchSink, turn: NodeId, note: &str) -> Result<NodeId> {
    let attrs = [(attr::ROLE, Value::from(Role::System)), (attr::BY, Value::from(ADVISOR)), (attr::STATUS, Value::from(MessageStatus::Done))];
    Ok(sink.commit(Draft::insert(turn, ElementKind::Message, attrs, note))?.node)
}

/// omp's composer prediction, for any harness: asks `model` for the message the user will most likely
/// send next, or with `alternatives` up to [`PREDICTION_CHOICES`] distinct ones, most likely first. Reads
/// the typed prompts and the final reply of the newest turns of `dom` now, so only that text moves into
/// the future; `None` when there is nothing to go on. The future yields no choices when the model has no
/// confident guess or fails, as a prediction is only ever a hint.
pub fn predict_prompt(model: Summarize, dom: &Dom, alternatives: bool) -> Option<impl Future<Output = Vec<String>> + Send + 'static> {
    let root = dom.root()?;
    let turns: Vec<NodeId> = dom.children_of_kind(root.id, ElementKind::Turn).map(|turn| turn.id).collect();
    let (mut chunks, mut size) = (Vec::new(), 0);
    for turn in turns.into_iter().rev() {
        if size >= PREDICTION_CONTEXT { break }
        let (mut chunk, mut reply) = (String::new(), None);
        for item in dom.children(turn).filter(|item| item.kind == ElementKind::Message && !item.is_thinking()) {
            match (item.str_attr(attr::ROLE), item.str_attr(attr::BY)) {
                // Prompts another agent relayed are not the user's own words.
                (Some("user"), by) if !by.is_some_and(|by| by.starts_with("delegate")) => chunk.push_str(&format!("user: {}\n", tail(&item.text))),
                (Some("assistant"), _) => reply = Some(item.text.as_str()),
                _ => {}
            }
        }
        if let Some(reply) = reply { chunk.push_str(&format!("assistant: {}\n", tail(reply))) }
        size += chunk.len();
        chunks.push(chunk);
    }
    let conversation: String = chunks.into_iter().rev().collect();
    if conversation.is_empty() { return None }
    let (ask, shape, reply) = if alternatives {
        (
            format!("Reply with up to {PREDICTION_CHOICES} different messages they might send next, one per line, most likely first, each exactly as the user would type it."),
            "- Make each line a different next step or intent, never a rewording of another line. Include only plausible ones; fewer lines is fine.\n\
             - One message per line, each usually under 20 words. No numbering, bullets, quotes, preamble or markdown.",
            "the user's likely next messages, one per line",
        )
    } else {
        ("Reply with that message only, exactly as the user would type it.".to_owned(), "- One line, usually under 20 words. No quotes, preamble or markdown.", "the user's next message only, exactly as they would type it")
    };
    let instructions = format!(
        "Predict the user's next message in this conversation with a coding agent. {ask}\n\
         - Write as the user: their voice, language, tone and typical length, judged only from the lines marked user. Mirror how they phrase requests.\n\
         - Follow up on the latest assistant reply: approve, redirect, ask for the next step, or report a result.\n\
         {shape}\n\
         - No confident guess: reply exactly {NO_PREDICTION}\n\n<conversation>\n"
    );
    let input = format!("{conversation}</conversation>\n\nReply with {reply}, or {NO_PREDICTION}.\n");
    Some(async move {
        let Ok(reply) = model(instructions, input).await.inspect_err(|error| tracing::debug!(%error, "prompt prediction failed")) else { return Vec::new() };
        if alternatives { parse_predictions(&reply) } else { parse_prediction(&reply).into_iter().collect() }
    })
}

fn tail(text: &str) -> &str {
    let text = text.trim();
    let cut = text.len().saturating_sub(PREDICTION_MESSAGE);
    &text[(cut..).find(|&at| text.is_char_boundary(at)).unwrap_or(text.len())..]
}

/// The reply as the one line the composer offers: whitespace collapsed, one pair of wrapping quotes
/// dropped; `None` for a skip, an empty reply or rambling.
fn parse_prediction(reply: &str) -> Option<String> {
    let text = reply.split_whitespace().collect::<Vec<_>>().join(" ");
    let unquoted = [('"', '"'), ('\u{201C}', '\u{201D}'), ('`', '`')].into_iter()
        .find_map(|(open, close)| text.strip_prefix(open)?.strip_suffix(close).filter(|inner| !inner.contains([open, close])))
        .map_or(text.as_str(), str::trim);
    (!unquoted.is_empty() && !unquoted.contains(NO_PREDICTION) && unquoted.chars().count() <= PREDICTION_MAX_CHARS).then(|| unquoted.to_owned())
}

/// An alternatives reply (one message per line, most likely first) as at most [`PREDICTION_CHOICES`]
/// distinct choices, as omp parses it: list markers and wrapping quotes stripped, a leading preamble line
/// ending in a colon, rambling lines and repeats up to case and punctuation dropped; a skip in place of the
/// most likely message declines them all.
fn parse_predictions(reply: &str) -> Vec<String> {
    let lines: Vec<&str> = reply.lines().map(strip_list_marker).filter(|line| !line.trim().is_empty()).collect();
    let (mut choices, mut seen) = (Vec::new(), std::collections::HashSet::new());
    for (at, line) in lines.iter().enumerate() {
        if choices.len() == PREDICTION_CHOICES { break }
        if choices.is_empty() && line.contains(NO_PREDICTION) { return Vec::new() }
        let Some(text) = parse_prediction(line) else { continue };
        if at == 0 && at + 1 < lines.len() && text.ends_with(':') { continue }
        let key = text.to_lowercase().split(|c: char| !c.is_alphanumeric()).filter(|word| !word.is_empty()).collect::<Vec<_>>().join(" ");
        if seen.insert(if key.is_empty() { text.clone() } else { key }) { choices.push(text) }
    }
    choices
}

/// `line` without a leading `-`, `*`, `•`, `1.` or `1)` marker that some models add despite the prompt.
fn strip_list_marker(line: &str) -> &str {
    let trimmed = line.trim_start();
    let digits = trimmed.bytes().take_while(u8::is_ascii_digit).count();
    let rest = trimmed.strip_prefix(['-', '*', '\u{2022}']).or_else(|| (1..=2).contains(&digits).then(|| trimmed[digits..].strip_prefix(['.', ')'])).flatten());
    rest.filter(|rest| rest.starts_with(char::is_whitespace)).map_or(line, str::trim_start)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn rule_front_matter_survives_lines_that_are_not_yaml() {
        let text = "---\ndescription: Style: Rust\nglobs: *.rs\nalwaysApply: true\n---\nUse rustfmt.\n";
        let rule = parse_rule("style".into(), "style.md".into(), text);
        assert!(rule.always);
        assert_eq!(rule.description.as_deref(), Some("Style: Rust"));
        assert_eq!(rule.body, "Use rustfmt.");
    }

    #[test]
    fn predictions_drop_quotes_skips_and_rambling() {
        for (reply, want) in [
            ("  run the tests\n", Some("run the tests")),
            ("\"ship it\"", Some("ship it")),
            ("\u{201C}looks good, merge\u{201D}", Some("looks good, merge")),
            ("`cargo test`", Some("cargo test")),
            ("say \"hi\" to them", Some("say \"hi\" to them")),
            ("NO_PREDICTION", None),
            ("\"\"", None),
            ("", None),
        ] {
            assert_eq!(parse_prediction(reply).as_deref(), want, "{reply:?}");
        }
        assert_eq!(parse_prediction(&"word ".repeat(120)), None, "rambling is not a prompt");
    }

    #[test]
    fn alternatives_drop_markers_preambles_repeats_and_extras() {
        let reply = "Here are some options:\n1. run the tests\n2) Run the tests!\n- \"open a PR\"\n\n* ship it\n\u{2022} fix lint\nmore";
        assert_eq!(parse_predictions(reply), ["run the tests", "open a PR", "ship it", "fix lint"]);
        assert_eq!(parse_predictions("- 2024 release:\nship it"), ["ship it"], "a colon line before others is a preamble");
        assert_eq!(parse_predictions("NO_PREDICTION\nship it"), Vec::<String>::new(), "a skip first declines them all");
        assert_eq!(parse_predictions("ship it\nNO_PREDICTION"), ["ship it"]);
        assert_eq!(parse_predictions("-flag stays\n10x faster"), ["-flag stays", "10x faster"], "a marker needs a space after it");
    }

    #[test]
    fn predictions_see_typed_prompts_and_final_replies_of_the_newest_turns() {
        let mut dom = Dom::new();
        let session = [(attr::ID, Value::from("s")), (attr::HARNESS, "echo".into()), (attr::NODE, "me".into()), (attr::CREATED, Value::Int(1))];
        let root = dom.commit(Draft::insert(NodeId::DOCUMENT, ElementKind::Session, session, ""), 0).unwrap().node;
        let long_reply = format!("{} Done.", "x".repeat(3 * PREDICTION_CONTEXT));
        let add_turn = |dom: &mut Dom, messages: [(&str, &str, &str); 4]| {
            let turn = dom.commit(Draft::insert(root, ElementKind::Turn, [(attr::STATUS, "done")], ""), 0).unwrap().node;
            for (role, extra, text) in messages {
                let attrs = [(attr::ROLE, role), (if extra == "thinking" { attr::KIND } else { attr::BY }, extra)];
                dom.commit(Draft::insert(turn, ElementKind::Message, attrs, text), 0).unwrap();
            }
        };
        let seen = std::sync::Arc::new(std::sync::Mutex::new(String::new()));
        let model: Summarize = {
            let seen = seen.clone();
            std::sync::Arc::new(move |_: String, input: String| -> futures::future::BoxFuture<'static, Result<String>> {
                *seen.lock().unwrap() = input;
                Box::pin(async { Ok("open a PR".to_owned()) })
            })
        };
        let ask = |dom: &Dom| {
            assert_eq!(futures::executor::block_on(predict_prompt(model.clone(), dom, false).expect("a conversation")), ["open a PR"]);
            seen.lock().unwrap().clone()
        };
        add_turn(&mut dom, [("user", "", "fix the build"), ("assistant", "", "Looking at the build"), ("assistant", "thinking", "hmm"), ("assistant", "", "Fixed; tests pass.")]);
        assert!(ask(&dom).starts_with("user: fix the build\nassistant: Fixed; tests pass.\n</conversation>"), "a turn's final reply, no thinking");
        add_turn(&mut dom, [("user", "", "now the docs"), ("user", "delegate", "relayed note"), ("assistant", "", long_reply.as_str()), ("system", "", "advisor note")]);
        let reply = &long_reply[long_reply.len() - PREDICTION_MESSAGE..];
        let input = ask(&dom);
        assert!(input.starts_with("user: fix the build\n") && input.contains(&format!("\nuser: now the docs\nassistant: {reply}\n</conversation>")), "a long reply keeps its end");
        let silent: Summarize = std::sync::Arc::new(|_: String, _: String| -> futures::future::BoxFuture<'static, Result<String>> { Box::pin(async { Ok(String::new()) }) });
        assert!(predict_prompt(silent, &Dom::new(), false).is_none());
    }
}
