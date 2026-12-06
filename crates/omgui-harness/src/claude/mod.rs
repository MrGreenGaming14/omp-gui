pub mod account;
mod activity;
mod attachments;
mod apps;
mod driver;
mod mapper;
mod permission;
mod task_output;
mod workflow;
pub mod native;
mod resume;
mod version;
pub use driver::{ClaudeAdapter, HOST_SERVER};
use omgui_core::attr;
use serde_json::{Value, json};
use std::collections::BTreeSet;
use std::path::{Path, PathBuf};

const FORK_OWNER_ATTR: &str = "x-omgui-host-claude-fork-owner";
pub const HARNESS: &str = "claude-code";
pub const PERMISSION_MODES: &[&str] = &["default", "plan", "dontAsk", "acceptEdits", "bypassPermissions", "auto"];
pub const EXECUTABLE: &str = "claude";

const USAGE: [(&str, &str); 4] = [
    (attr::INPUT_TOKENS, "input_tokens"),
    (attr::OUTPUT_TOKENS, "output_tokens"),
    (attr::CACHE_READ_TOKENS, "cache_read_input_tokens"),
    (attr::CACHE_WRITE_TOKENS, "cache_creation_input_tokens"),
];

/// Claude Code stream input carries reminders as separate, tagged user content blocks.
fn user_content(text: &str, context: &[omgui_contracts::harness::ContextBlock], attachments: Vec<Value>) -> Value {
    if context.is_empty() && attachments.is_empty() { return Value::String(text.to_owned()) }
    let reminders = context.iter().map(|block| {
        if let Some(instruction) = block.instruction() {
            json!({"type": "text", "text": format!("<system-reminder>\n{instruction}\n</system-reminder>")})
        } else {
            json!({"type": "text", "text": block.text()})
        }
    });
    Value::Array(std::iter::once(json!({"type": "text", "text": text})).chain(attachments).chain(reminders).collect())
}

fn servers_with_status(servers: &Value, status: &str) -> BTreeSet<String> {
    servers.as_array().into_iter().flatten()
        .filter(|row| row["status"] == status)
        .filter_map(|row| row["name"].as_str().filter(|name| !name.is_empty()).map(str::to_owned))
        .collect()
}

fn call_title(input: &Value) -> Option<String> {
    const KEYS: [&str; 9] = ["description", "command", "file_path", "notebook_path", "path", "pattern", "url", "query", "prompt"];
    let text = KEYS.iter().find_map(|key| input.get(*key)?.as_str().filter(|s| !s.trim().is_empty()))?;
    Some(omgui_util::text::first_line(text, 120))
}

pub(crate) fn home(user_home: &Path) -> PathBuf {
    crate::kit::native::tool_home("CLAUDE_CONFIG_DIR", user_home, ".claude")
}
