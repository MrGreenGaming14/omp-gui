mod scripted;

pub use scripted::{ScriptedAdapter, Seen};

use crate::kit::NativeCodec;
use omgui_core::{Dom, Draft, MemorySink, Patch, PatchSink};
use omgui_util::error::Result;
use std::collections::BTreeMap;
use std::io;
use std::path::{Path, PathBuf};
use std::time::Duration;
use tokio::sync::watch;

#[derive(Default)]
pub struct WatchSink {
    pub inner: MemorySink,
    pub seq: watch::Sender<u64>,
}

impl PatchSink for WatchSink {
    fn commit_at(&self, draft: Draft, ts: i64) -> Result<Patch> {
        let patch = self.inner.commit_at(draft, ts)?;
        self.seq.send_replace(patch.seq);
        Ok(patch)
    }
}

impl WatchSink {
    pub async fn until(&self, what: &str, done: impl Fn(&Dom) -> bool) {
        let mut seq = self.seq.subscribe();
        let wait = async {
            while !self.inner.with_dom(&done) {
                seq.changed().await.expect("the sender lives in self");
            }
        };
        if tokio::time::timeout(Duration::from_secs(20), wait).await.is_err() {
            panic!("timed out waiting for {what}:\n{}", self.inner.with_dom(omgui_core::xml::to_string));
        }
    }
}

pub fn round_trip<C: NativeCodec>(native: &Path) {
    let import = |path: &Path| {
        let sink = MemorySink::new();
        C::import(path, &sink).unwrap_or_else(|e| panic!("importing {}: {e}", path.display()));
        sink.dom()
    };
    let first = import(native);
    let dir = tempfile::tempdir().unwrap();
    let out = dir.path().join(native.file_name().unwrap_or("session".as_ref()));
    C::export(&first, &out).unwrap_or_else(|e| panic!("exporting {}: {e}", native.display()));
    assert_eq!(omgui_core::xml::to_string(&import(&out)), omgui_core::xml::to_string(&first), "{}", native.display());
}

const SCRIPT: &str = r#"#!/usr/bin/env bash
dir='@DIR@'
if [[ "$1" == "--version" ]]; then cat "$dir/version"; exit 0; fi
printf '%s\n' "$@" > "$dir/args"
env > "$dir/env"
# MSYS bash on Windows rewrites the temp variables to /tmp; record the Windows folders the harness was given.
if command -v cygpath > /dev/null; then
  for key in TEMP TMP TMPDIR; do [[ -n "${!key-}" ]] && printf '%s=%s\n' "$key" "$(cygpath -w "${!key}")" >> "$dir/env"; done
fi
: > "$dir/stdin.log"
declare -A ids
exec 3< "$dir/script"
while IFS= read -r step <&3 || [[ -n "$step" ]]; do
  # Transcript fixtures may have CRLF when checked out on Windows.
  step="${step%$'\r'}"
  case "$step" in
    '' | '#'*) ;;
    '> '*)
      out="${step:2}"
      for k in "${!ids[@]}"; do out="${out//"{{$k}}"/${ids[$k]}}"; done
      printf '%s\n' "$out" ;;
    '< '*)
      spec="${step:2}"; want="${spec%% *}"; name=""
      if [[ "$spec" == *' '* ]]; then name="${spec#* }"; fi
      if ! IFS= read -r line; then exit 0; fi
      printf '%s\n' "$line" >> "$dir/stdin.log"
      if [[ "$line" != *"\"type\":\"$want\""* && "$line" != *"\"method\":\"$want\""* && "$line" != *"\"id\":\"$want\""* ]]; then
        echo "fake harness: expected $want, got $line" >&2; exit 3
      fi
      if [[ -n "$name" && "$line" =~ \"id\":\"?([^\",}]*) ]]; then ids[$name]="${BASH_REMATCH[1]}"; fi ;;
    'stderr '*) echo "${step:7}" >&2 ;;
    'exit '*) exit "${step:5}" ;;
  esac
done
while IFS= read -r line; do printf '%s\n' "$line" >> "$dir/stdin.log"; done
exit 0
"#;

#[derive(Debug, Clone)]
pub struct FakeProcess {
    dir: PathBuf,
    executable: PathBuf,
}

impl FakeProcess {
    pub fn install(dir: &Path, script: &str) -> io::Result<Self> {
        let executable = dir.join("harness");
        std::fs::write(dir.join("script"), script)?;
        std::fs::write(dir.join("version"), "19.0.0\n")?;
        omgui_util::exec::write_executable(&executable, SCRIPT.replace("@DIR@", &dir.display().to_string().replace('\\', "/")))?;
        let executable = omgui_util::exec::resolve(&executable);
        Ok(Self { dir: dir.to_path_buf(), executable })
    }

    pub fn executable(&self) -> &Path {
        &self.executable
    }

    pub fn args(&self) -> Vec<String> {
        std::fs::read_to_string(self.dir.join("args")).map(|t| t.lines().map(str::to_owned).collect()).unwrap_or_default()
    }

    /// The environment the fake harness was last started with.
    pub fn env(&self) -> BTreeMap<String, String> {
        let text = std::fs::read_to_string(self.dir.join("env")).unwrap_or_default();
        text.lines().filter_map(|line| line.split_once('=').map(|(key, value)| (key.to_owned(), value.to_owned()))).collect()
    }

    pub fn received(&self) -> Vec<serde_json::Value> {
        let text = std::fs::read_to_string(self.dir.join("stdin.log")).unwrap_or_default();
        text.lines().filter_map(|line| serde_json::from_str(line).ok()).collect()
    }
}

#[cfg(feature = "omp")]
pub fn handshake_v2() -> String {
    r#"> {"type":"ready","protocolVersion":1,"supportedProtocolVersions":[1,2],"maxFrameBytes":1048576,"maxReassembledFrameBytes":67108864,"supportsBashExcludeFromContext":true}
< negotiate_protocol neg
> {"type":"response","id":"{{neg}}","command":"negotiate_protocol","success":true,"data":{"protocolVersion":2}}
"#
    .to_owned()
}
