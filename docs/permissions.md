# Permissions and trust

Oh My GUI is a local desktop app. It runs AI harnesses (omp, Claude Code, Codex, OpenCode, …) on your machine and, when you set it up, talks to your own other devices. This page explains the trust boundaries: what is allowed to run, what a peer can see or change, and what the built-in protections do — and do not — guarantee.

Live verification of the networking pieces is still in progress; see [Verified status](#verified-status).

## Who runs what

| Component | What it does | Trust boundary |
| --- | --- | --- |
| The app (`omgui`) | UI, sessions, config, grants, MCP and sandbox clients | Your user account |
| A harness (omp, Claude Code, …) | The actual model conversation; owns its own provider credentials | Its own store; the app never reads provider credentials |
| MCP servers | Tools the agent can call (browser, documents, third-party servers) | Subprocesses running with your user permissions |
| `omgui-netd` | Companion daemon for peer transport (QUIC/TCP), Tailscale node management, and SSH client connections | A local helper process; it never holds the node's private key |
| `omgui-sandbox-stub` | Executes sandboxed task commands | Spawned per task with an isolated workspace |

**The node key stays in the app process.** The `omgui-netd` helper never receives the key, and authorization for peer actions is decided by the app, not the daemon.

## Peer identity and grants

- Each node has an Ed25519 keypair (see [data.md](data.md)). A node's public key is its **identity**; how to reach the node (its addresses) is discovered via LAN discovery or Tailscale, or entered manually when adding a peer. Don't rely on a public key as a reachable endpoint.
- Sharing is **grant-based**. A grant is a signed token bound to a specific holder key, with scopes and an expiry. When a peer connects, the app issues a random challenge; the peer must prove possession of each grant by signing the challenge with its own key. A stolen token is useless without the holder's private key.
- Grants are checked on the serving side when a connection opens, and revocation is recorded and re-checked on every connection and every patch. Issuing, renewing, narrowing, and revoking all go through the Peers panel; received grants are renewed automatically before expiry when the issuer is reachable.
- A grant can be marked **reshareable** or not. Resharing appends a block signed by the new holder; a grant that may not be reshared cannot be passed on.

### Grant kinds

| Grant | What it covers | Actions |
| --- | --- | --- |
| Session | One session by id | view, suggest, drive, fork |
| Prompt | One turn inside a session | view, suggest, drive, fork |
| Project | One project (digests/context) | view, suggest, drive, fork |
| Future sessions | Sessions created after a time | view, suggest, drive, fork |
| SSH host | One configured remote host | read, write, exec |
| Surface | One surface URI (e.g. `surface://browser/…`) | view, drive |
| Sandbox | Run sandbox tasks on this node | exec |
| Folder | One folder path | read, write |

Drive implies suggest and view; write implies read. Session changes from a peer are validated per patch: a peer can only modify nodes its grant covers, cannot write host-only metadata or native records, and answers to decisions are refused when the decision is outside the grant or no longer waiting.

## LAN, Tailscale, and the netd daemon

**LAN discovery (default, "Off" Tailscale mode).** Instances on the same subnet find each other with mDNS and talk directly on UDP port 31415 (QUIC), falling back to TCP 31415 when QUIC can't connect. There is no relay and no cloud dependency in this mode; the old self-hosted relay setting is no longer used, and peers connect directly.

- **Firewall caveat**: inbound traffic on port 31415 may be blocked by your OS firewall (Windows often needs an allow rule for `omgui-netd.exe` on Private networks). If discovery or direct connections fail, check the firewall before anything else. TCP fallback uses the same port.
- The mDNS announcement contains your node name, public key, and TCP port (see [data.md](data.md)).

**Tailscale modes.** `system` reuses an OS-installed Tailscale (it scans the tailnet with the `tailscale` CLI). `builtin` starts an app-managed Tailscale node on demand: you sign in through the browser, and its state is kept under `<data>/node/tsnet`. Switching back to `off` stops the embedded node; signing out deletes its state (part of the pending live verification, issue #635 check M14). Traffic between peers inside a tailnet is encrypted by Tailscale and may transit Tailscale's DERP relays when a direct path is unavailable. Headscale control-server configuration is no longer supported.

### Verified status

The two-machine checks in [#635](https://github.com/MrGreenGaming14/omp-gui/issues/635) are still open. Earlier tests found issues on an earlier build; they do not validate this nightly. The mode captions describe configuration, not verified coverage. Test your own remote workflow before relying on it.

## Shared sessions, folders, and surfaces

- **Sessions**: grant `view` (watch), `suggest`, `drive` (edit), or `fork` (copy to your own node). A viewer only receives the parts of the session its grant covers; the live projection filters by grant and stops when the grant ends. Answers to decisions require a drive grant that covers the decision.
- **Folders**: a folder grant names a specific path. The server canonicalizes the shared root, requires the root itself to be covered by the grant, confines every access to that root, refuses to write through symlinks, and writes files atomically. Files over 16 MiB are refused over the peer link (`omgui-p2p/src/protocols/folder.rs`).
- **Surfaces**: a surface grant names one surface URI (for example a browser tab or a document) and allows view or drive while it is live. There is no separate "browser relay": the app's browser surface runs its own Chrome/Chromium instance (found by the app), not your personal browser tabs — no extension is involved. A peer sees a surface only when you grant that surface's URI, and only while the grant is live. Frame encoding for peers is tied to the optional `remote-video` build feature, which is off by default; without it, peers receive frames as the source produces them (raw pixels or JPEG screencast). Surface sharing over the network is not part of the finished live test matrix (issue #635 covers LAN/Tailscale, shared sessions, folders, sandbox, and SSH).

## SSH remote hosts

Remote hosts (Terminal tab, `remote_bash`, `remote_file`) are configured in Settings with explicit limits:

- `allowed_paths` — required for file operations. Use absolute paths on the remote host, such as `/srv/app`, without `..` segments. `~` is not expanded. Paths outside the listed ones are refused.
- `read_only` — default true; every mutating action (write, edit, command) is refused while read-only.
- `commands` — default false; `remote_bash` shell commands are refused unless enabled.
- `auto_approve` — default false; without it, commands and writes wait for an explicit approval prompt.

The desktop **Remote shell** tile uses the same SSH transport and host configuration: it opens a login shell only on a configured host, asks you to trust or reject a host key, and never starts a local shell. Its scrollback is bounded on both sides, and closing the app closes its shells.

These limits apply to the file operations of `remote_bash` and `remote_file`. They are not isolation: commands and the interactive Terminal run on the remote machine with the remote user account's powers, and the Terminal is not confined to `allowed_paths`. Every remote action is written to the local audit log with its outcome (ok / refused / denied / cancelled / timed out). On first connection the app asks you to trust the host key; the fingerprint is shown, and acceptance records the key in your `~/.ssh/known_hosts` only. Authentication uses your ssh-agent; private keys are never read by the app.

## Imported scripts, profiles, and tiles

Profiles you download or copy in carry an `Imported` marker from archive import; editing and re-saving the profile does not remove it. Running an imported button or a scripted tile first shows an approval that lists what **that specific control** wants (its shell commands and prompts) — prompts are per button/tile, not one shared blanket prompt. You choose:

- **Run once** — allowed for this run only, then it must be approved again.
- **Trust this code** — the script's digest is recorded in `config.toml` (`approved_scripts`), so that script's future runs don't ask, including commands or prompts it generates later.

Trust is scoped and conservative:

- Replacing a script file invalidates any pending trust approval for its button; editing a step changes what is trusted.
- A trusted import does not let nested buttons run without their own approval.
- Tiles gate privileged effects (shell, prompt, task) and `stream` subscriptions the same way; denials are recorded per instance (see [tiles.md](tiles.md#trust)).
- Scripts run with your user account's permissions — trust only code you understand and author.

## MCP servers

MCP servers are subprocesses (stdio) or HTTP endpoints you configure. The app can import server definitions from your existing `~/.claude.json`, project `.mcp.json`, `~/.cursor/mcp.json`, and `~/.codex/config.toml` (`omgui-mcp/src/import.rs`). They run with your user permissions and can access whatever the user account can access. Points to know:

- Adding a server makes its tools available to sessions; enable/disable per server and per project.
- `env` and `headers` values (which may contain API tokens) are stored in plain text in `config.toml`.
- MCP servers are not sandboxed. A compromised or malicious server can read and write files as your user, so treat third-party servers as code you are running.

## Jams

The Jam tile's permissions picker controls program nodes and app tools that make changes, such as delegating or editing a graph. **Ask first** prompts for those app actions and for unapproved programs. **Auto agents** skips prompts for the app actions only. **Full access** also runs programs without prompting, including programs already waiting for approval. Read-only app tools do not need approval, and harness tools such as shell and file edits still follow each member's chat permissions. Changes apply immediately and set the default for new jams. See [Jams](user-guide.md#jams).

## Sandboxing: change isolation vs OS sandbox

The **sandbox_task** tool (see the [user guide](user-guide.md)) runs a worker agent whose commands and file operations happen in a sandbox. There are two very different kinds of isolation, and the docs are careful to distinguish them:

**Change isolation (separate checkout).** A task with isolation requested must run in a Git repository. OMGUI uses a copy-on-write ovnfs checkout on supported systems when the executable is installed and otherwise a Git worktree or clone. The patch reflects edits made by the task, not the user's pre-existing staged, unstaged or untracked work. You review it before applying it to the original checkout. A separate checkout is not an OS sandbox.

**Workspace copying (Docker and VM providers).** Docker and VMs receive a project copy, and successful runs write back only what changed, based on a manifest. With change isolation enabled, that write-back is to the separate checkout, not to your original. The copy is guarded:

- The workspace may not be your home folder, the temp folder, a parent of either, or a drive root — `sandbox_task` must run from a project folder (`omgui-sandbox/src/sync.rs`, `refuse_broad`).
- The copy is capped (20,000 files / 1 GiB).
- Write-back checks for edits made on the host during the run and refuses to write through a replaced directory link.
- The **Local** provider without isolation runs in the workspace directly — no worktree, no copy.

**What is not guaranteed.** Local tasks can still reach anything your user account can. Use trusted Docker images and VM disks and kernels: the container or guest controls the worker's command results and receives a copy of the files in scope. Model calls and credentials stay with the host harness; do not put secrets in the workspace you send. Electron refuses sandbox worker approval requests and does not allow calls to override saved provider settings.

## Rollback and data caveats

Channel behavior, rollback availability, and what updating does to your data are described in [updates.md](updates.md). Notably, updating or rolling back never restores a snapshot of your user data (see also [data.md](data.md)).

## If something is blocked

Denials are intentional and come with a reason shown in the UI (refused by host limits, no grant, outside shared folder, decision not waiting, …). For help with connectivity, approvals, or peers, see [troubleshooting.md](troubleshooting.md). For the operational side of using grants, shares, and the sandbox, see the [user guide](user-guide.md).

## Related

- [Data](data.md) — where everything is stored and how to back it up.
- [User guide](user-guide.md) — working with peers, grants, and the sandbox.
- [Troubleshooting](troubleshooting.md) — connectivity and approval issues.
- [#635](https://github.com/MrGreenGaming14/omp-gui/issues/635) — the pending live verification checklist for `omgui-netd` LAN/Tailscale behavior.
- [README](README.md) — index of the documentation.
