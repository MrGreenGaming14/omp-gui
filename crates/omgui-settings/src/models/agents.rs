use std::path::{Path, PathBuf};

use omgui_util::error::{Context, Errc, Error, Result, fail};
use omgui_util::fs::write_atomic;

use super::files::invalid;
use super::selector::THINKING_LEVELS;
use super::yaml::{Yaml, YamlDocument, ystr, ystrs};

const MAX_NAME_LEN: usize = 64;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ModelSpec {
    One(String),
    Chain(Vec<String>),
}

impl ModelSpec {
    pub fn entries(&self) -> &[String] {
        match self {
            Self::One(m) => std::slice::from_ref(m),
            Self::Chain(c) => c,
        }
    }
}

#[derive(Debug, Clone)]
pub struct AgentDefinition {
    open: String,
    close: String,
    crlf: bool,
    front: YamlDocument,
    body: String,
}

impl AgentDefinition {
    pub fn new(name: &str, description: &str) -> Result<Self> {
        let front = YamlDocument::parse("", "agent")?;
        let mut def = Self { open: "---\n".into(), close: "---\n".into(), crlf: false, front, body: String::new() };
        def.set_name(name)?;
        def.set_description(description)?;
        Ok(def)
    }

    pub fn name(&self) -> &str { agent_name(&self.front) }
    pub fn description(&self) -> &str { self.str_key("description").unwrap_or("") }
    pub fn thinking_level(&self) -> Option<&str> { self.str_key("thinkingLevel") }
    pub fn tools(&self) -> Option<Vec<String>> { self.list_key("tools") }
    pub fn spawns(&self) -> Option<Vec<String>> { self.list_key("spawns") }
    pub fn body(&self) -> &str { &self.body }
    pub fn set_name(&mut self, name: &str) -> Result<()> { self.front.set(&["name"], ystr(name)) }
    pub fn set_description(&mut self, description: &str) -> Result<()> { self.front.set(&["description"], ystr(description)) }
    pub fn set_thinking_level(&mut self, level: Option<&str>) -> Result<()> { self.front.put(&["thinkingLevel"], level.map(ystr)) }
    pub fn set_tools(&mut self, tools: Option<Vec<String>>) -> Result<()> { self.front.put(&["tools"], tools.map(ystrs)) }
    pub fn set_spawns(&mut self, spawns: Option<Vec<String>>) -> Result<()> { self.front.put(&["spawns"], spawns.map(ystrs)) }
    pub fn set_body(&mut self, body: impl Into<String>) { self.body = body.into() }

    pub fn model(&self) -> Option<ModelSpec> {
        match self.front.get(&["model"])? {
            Yaml::String(s) => Some(ModelSpec::One(s.clone())),
            Yaml::Array(items) => Some(ModelSpec::Chain(items.iter().filter_map(|i| i.as_str().map(str::to_owned)).collect())),
            _ => None,
        }
    }

    pub fn set_model(&mut self, model: Option<ModelSpec>) -> Result<()> {
        self.front.put(&["model"], model.map(|m| match m {
            ModelSpec::One(m) => ystr(m),
            ModelSpec::Chain(c) => ystrs(c),
        }))
    }

    pub fn to_text(&self) -> String {
        let front = self.front.text();
        let front = if self.crlf { front.replace('\n', "\r\n") } else { front.to_owned() };
        format!("{}{front}{}{}", self.open, self.close, self.body)
    }

    fn str_key(&self, key: &str) -> Option<&str> {
        self.front.get(&[key])?.as_str()
    }

    fn list_key(&self, key: &str) -> Option<Vec<String>> {
        match self.front.get(&[key])? {
            Yaml::Array(items) => Some(items.iter().filter_map(|i| i.as_str().map(str::to_owned)).collect()),
            Yaml::String(s) => Some(vec![s.clone()]),
            _ => None,
        }
    }
}

pub struct FrontMatter<'a> {
    pub open: &'a str,
    pub close: &'a str,
    pub crlf: bool,
    pub front: String,
    pub body: &'a str,
}

pub fn split_front_matter(text: &str) -> Result<FrontMatter<'_>> {
    let mut lines = text.split_inclusive('\n');
    let Some(open) = lines.next().filter(|l| l.trim_end() == "---") else {
        return fail(Errc::Parse, "agent file: the first line must be `---`");
    };
    let crlf = open.ends_with("\r\n");
    let (mut offset, mut front, mut close) = (open.len(), String::new(), None);
    for line in lines {
        offset += line.len();
        if line.trim_end() == "---" {
            close = Some(line);
            break;
        }
        front.push_str(line);
    }
    let Some(close) = close else {
        return fail(Errc::Parse, "agent file: the frontmatter is not closed by a `---` line");
    };
    let front = if crlf { front.replace("\r\n", "\n") } else { front };
    Ok(FrontMatter { open, close, crlf, front, body: &text[offset..] })
}

fn agent_name(front: &YamlDocument) -> &str {
    front.get(&["name"]).and_then(Yaml::as_str).unwrap_or("")
}

fn parse_front(text: &str) -> Result<(FrontMatter<'_>, YamlDocument)> {
    let parts = split_front_matter(text)?;
    let front = YamlDocument::parse(&parts.front, "agent frontmatter")?;
    Ok((parts, front))
}

pub fn parse(text: &str) -> Result<AgentDefinition> {
    let (FrontMatter { open, close, crlf, body, .. }, front) = parse_front(text)?;
    Ok(AgentDefinition { open: open.to_owned(), close: close.to_owned(), crlf, front, body: body.to_owned() })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AgentSource {
    User,
    Project,
}

#[derive(Debug, Clone)]
pub struct AgentFile {
    pub definition: AgentDefinition,
    pub path: PathBuf,
    pub source: AgentSource,
    pub enabled: bool,
}

struct Candidate {
    path: PathBuf,
    source: AgentSource,
    enabled: bool,
}

pub struct AgentSummary {
    pub name: String,
    pub path: PathBuf,
    pub enabled: bool,
}

type Listing<T> = (Vec<T>, Vec<(PathBuf, Error)>);

fn read(path: &Path) -> Result<String> {
    std::fs::read_to_string(path).with_context(|| path.display())
}

fn ordered<T>((mut files, mut broken): Listing<T>, key: impl Fn(&T) -> (&str, &Path)) -> Listing<T> {
    files.sort_by(|a, b| {
        let (a, path_a) = key(a);
        let (b, path_b) = key(b);
        a.to_lowercase().cmp(&b.to_lowercase()).then_with(|| path_a.cmp(path_b))
    });
    broken.sort_by(|a, b| a.0.cmp(&b.0));
    (files, broken)
}

// A complete directory walk returns the paths whose metadata was deferred.
// Full listings include every candidate, so their deferred vector stays empty.
fn scan<T>(
    agent_dir: &Path,
    project: Option<&Path>,
    listing: &mut Listing<T>,
    mut select: Option<&mut dyn FnMut(&Path) -> bool>,
    mut visit: impl FnMut(Candidate, std::fs::Metadata, &mut Listing<T>),
) -> Option<Vec<PathBuf>> {
    let mut deferred = Vec::new();
    let mut complete = true;
    let dirs = [(agent_dir.join("agents"), AgentSource::User)].into_iter().chain(project.map(|p| (p.join(".omp").join("agents"), AgentSource::Project)));
    for (dir, source) in dirs {
        let entries = match std::fs::read_dir(&dir) {
            Ok(entries) => entries,
            Err(e) if e.kind() == std::io::ErrorKind::NotFound => continue,
            Err(e) => {
                listing.1.push((dir, Error::from(e)));
                complete = false;
                continue;
            }
        };
        for entry in entries {
            let Ok(entry) = entry else { complete = false; continue };
            let path = entry.path();
            let Some(name) = path.file_name().and_then(|name| name.to_str()) else { continue };
            let enabled = name.ends_with(".md");
            if !(enabled || name.ends_with(".md.disabled")) { continue }
            if let Some(matches) = &mut select {
                // A directory or symlink cannot supply a draft. Check its metadata
                // now: even a non-file can be in an unsearchable directory.
                if entry.file_type().is_ok_and(|kind| !kind.is_file()) {
                    if complete && path.symlink_metadata().is_err() { complete = false; }
                    continue;
                }
                if !matches(&path) {
                    if complete { deferred.push(path); }
                    continue;
                }
            }
            let Ok(meta) = path.symlink_metadata() else { complete = false; continue };
            if meta.is_file() { visit(Candidate { path, source, enabled }, meta, listing); }
        }
    }
    complete.then_some(deferred)
}

/// Resolve an opaque selection against the same roots and filenames as the editor.
/// Only a failed read needs to check whether every sibling was inspectable.
pub fn find_path(
    agent_dir: &Path, project: Option<&Path>, mut matches: impl FnMut(&Path) -> bool,
) -> Option<(PathBuf, impl FnOnce() -> bool)> {
    let mut listing = Listing::<()>::default();
    let mut selected = None;
    let mut matched = false;
    let deferred = scan(agent_dir, project, &mut listing, Some(&mut |path| {
        if matched { return false }
        matched = matches(path);
        matched
    }), |file, _, _| selected = Some(file.path));
    let complete = move || deferred.is_some_and(|paths| paths.iter().all(|path| path.symlink_metadata().is_ok()));
    Some((selected?, complete))
}

pub fn list(agent_dir: &Path, project: Option<&Path>) -> Listing<AgentFile> {
    let mut listing = Listing::default();
    let _ = scan(agent_dir, project, &mut listing, None, |candidate, _, (files, broken)| {
        let Candidate { path, source, enabled } = candidate;
        match read(&path).and_then(|text| parse(&text)) {
            Ok(definition) => files.push(AgentFile { definition, path, source, enabled }),
            Err(e) => broken.push((path, e)),
        }
    });
    ordered(listing, |file| (file.definition.name(), &file.path))
}

/// A pre-read snapshot for callers that can skip loading unchanged definitions.
pub struct Discovery {
    entries: Vec<(Candidate, std::fs::Metadata)>,
    listing: Listing<AgentSummary>,
    complete: bool,
}

pub fn discover(agent_dir: &Path, project: Option<&Path>) -> Discovery {
    let mut entries = Vec::new();
    let mut listing = Listing::default();
    let complete = scan(agent_dir, project, &mut listing, None, |file, meta, _| entries.push((file, meta))).is_some();
    entries.sort_unstable_by(|a, b| a.0.path.cmp(&b.0.path));
    Discovery { entries, listing, complete }
}

impl Discovery {
    pub fn metadata(&self) -> Option<impl Iterator<Item = (&Path, &std::fs::Metadata)>> {
        self.complete.then(|| self.entries.iter().map(|(file, meta)| (file.path.as_path(), meta)))
    }

    /// Validate the entire file as UTF-8, but retain only the routing fields and sort key.
    pub fn load(self) -> Listing<AgentSummary> {
        let (mut files, mut broken) = self.listing;
        for (Candidate { path, enabled, .. }, _) in self.entries {
            // Keep the regular-file check next to the read, even when discovery
            // was earlier. A vanished or non-regular entry invalidates the hint.
            let name = match path.symlink_metadata() {
                Ok(meta) if meta.is_file() => read(&path).and_then(|text| {
                    let (_, front) = parse_front(&text)?;
                    Ok(agent_name(&front).to_owned())
                }),
                Ok(_) => Err(invalid("agent", "not a regular file")),
                Err(e) => Err(Error::from(e)),
            };
            match name {
                Ok(name) => files.push(AgentSummary { name, path, enabled }),
                Err(e) => broken.push((path, e)),
            }
        }
        ordered((files, broken), |file| (&file.name, &file.path))
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct FieldError {
    pub field: &'static str,
    pub message: String,
}

fn name_problem(name: &str) -> Option<String> {
    match name {
        "" => Some("is required".into()),
        _ if name.len() > MAX_NAME_LEN => Some(format!("must be at most {MAX_NAME_LEN} characters")),
        _ if name.starts_with('.') => Some("must not start with '.'".into()),
        _ if !name.chars().all(|c| c.is_ascii_alphanumeric() || matches!(c, '-' | '_' | '.')) => Some("may only contain ASCII letters, digits, '-', '_' and '.'".into()),
        _ => None,
    }
}

pub fn validate(def: &AgentDefinition, known_tools: &[String], known_agents: &[String]) -> Vec<FieldError> {
    let mut errors = Vec::new();
    let mut push = |field: &'static str, message: String| errors.push(FieldError { field, message });
    let name = def.name();
    if let Some(problem) = name_problem(name) {
        push("name", format!("name {problem}"));
    }
    if def.description().trim().is_empty() {
        push("description", "description is required".into());
    }
    for tool in def.tools().unwrap_or_default().iter().filter(|t| !known_tools.is_empty() && !known_tools.contains(t)) {
        push("tools", format!("unknown tool '{tool}'"));
    }
    for spawn in def.spawns().unwrap_or_default() {
        if spawn == name {
            push("spawns", "an agent cannot spawn itself".into());
        } else if !known_agents.is_empty() && !known_agents.contains(&spawn) {
            push("spawns", format!("unknown agent '{spawn}'"));
        }
    }
    if let Some(level) = def.thinking_level().filter(|l| !THINKING_LEVELS.contains(l)) {
        push("thinkingLevel", format!("unknown thinking level '{level}'"));
    }
    if def.model().is_some_and(|m| m.entries().is_empty() || m.entries().iter().any(|m| m.trim().is_empty())) {
        push("model", "model entries must not be empty".into());
    }
    errors
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Overwrite {
    No,
    Yes,
}

fn disabled_twin(path: &Path) -> PathBuf {
    let mut s = path.as_os_str().to_owned();
    s.push(".disabled");
    PathBuf::from(s)
}

fn refuse_existing(path: &Path) -> Result<()> {
    if path.symlink_metadata().is_ok() {
        return fail(Errc::AlreadyExists, format!("{} already exists", path.display()));
    }
    Ok(())
}

pub fn write(dir: &Path, def: &AgentDefinition, overwrite: Overwrite) -> Result<PathBuf> {
    if let Some(problem) = name_problem(def.name()) {
        return Err(invalid("name", problem));
    }
    let path = dir.join(format!("{}.md", def.name()));
    if overwrite == Overwrite::No {
        refuse_existing(&path)?;
        refuse_existing(&disabled_twin(&path))?;
    }
    write_atomic(&path, def.to_text().as_bytes(), None).with_context(|| path.display())?;
    Ok(path)
}

pub fn set_enabled(path: &Path, enabled: bool) -> Result<PathBuf> {
    let name = path.to_string_lossy();
    let target = match name.strip_suffix(".disabled") {
        Some(stripped) if enabled && stripped.ends_with(".md") => PathBuf::from(stripped),
        None if !enabled && name.ends_with(".md") => disabled_twin(path),
        _ => return Ok(path.to_owned()),
    };
    refuse_existing(&target)?;
    std::fs::rename(path, &target).with_context(|| path.display())?;
    Ok(target)
}

pub fn delete(path: &Path) -> Result<()> {
    std::fs::remove_file(path).with_context(|| path.display())
}

#[cfg(test)]
mod tests;
