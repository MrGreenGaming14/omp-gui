# Data

This page explains what Oh My GUI stores on your machine, where it lives, what leaves your computer, and how to back it up, migrate it, and remove it deliberately. It complements the [user guide](user-guide.md) (operational examples) and [troubleshooting](troubleshooting.md) (help when something goes wrong).

## Where app data lives

All app data is under one folder, called `<data>` on this page. `<data>` is the `omgui` folder itself; every path below is relative to it. The app resolves it in this order:

1. `$XDG_DATA_HOME/omgui` when `XDG_DATA_HOME` is set to an absolute path,
2. otherwise `~/.local/share/omgui` on every OS, including Windows and macOS (for example `C:\Users\you\.local\share\omgui`),
3. `%APPDATA%\omgui` only when there is no home directory.

See the `<data>` note in [themes.md](themes.md). On the very first run after a rename, the app moves an older `loa` folder in the same parent location to `omgui` once (`omgui_util::fs::migrate_data_dir`, used in `omgui/src/services.rs`). After that the folder is always `omgui`.

### What is in `<data>`

The paths below are relative to `<data>`; for example `config.toml` is `<data>/config.toml`.
| Path | Contents |
| --- | --- |
| `config.toml` | The app's settings, TOML, schema version 1 (`omgui-settings/src/app`). Includes MCP server definitions, remote hosts, update settings, approved script digests, theme/profile pointers and network settings. |
| `logs/omgui.log`, `logs/omgui.1.log` | Log file plus the previous run's log (rotated at startup). Set `OMGUI_LOG=debug` before launching for debug-level logging (`omgui/src/main.rs`). |
| `sessions/<id>/` | One folder per session: `journal.loaj` (append-only patch journal, protobuf on disk — [`omgui-bus/src/journal.rs`]) plus snapshot files written every 1,000 patches, keeping the two newest. XML export is a debug aid only; the journal is the real format. |
| `boards/<root id>/` | One jam board per root session, stored like a session journal: channels, posts, replies, member status lines and graph run records. Boards are separate from `sessions/`, so they don't appear in session lists and forks or rewinds don't change them. |
| `jams/<name>.toml` | Your own saved jam graphs, usable in every project. A project's `.omp/jams/<name>.toml` with the same name is used instead. |
| `projects/` | Per-project settings `<name>.json` and ideas notes `<name>.ideas.md` (`omgui-projects/src/settings.rs`). No project files are written into your repositories. |
| `profiles/<slug>/` | User profiles: `profile.toml`, plus `scripts/`, `fonts/`, and per-tile instance state under `tiles/` (`omgui-settings/src/app/profile.rs`, `omgui-ui-profiles`). |
| `node.key` | Fallback node private key file, only used when the OS keychain is unavailable (see below). |
| `node/tsnet/` | State of an app-managed built-in Tailscale node (`tailscaled.state` etc.), present only while a built-in Tailscale sign-in exists. |
| `node/peers.sqlite` | Known peers, discovery sources and their saved endpoints (`omgui-p2p/src/peers_db.rs`). |
| `grants.db` | SQLite with issued grants, received grants and revocations (`omgui-trust/src/store.rs`). |
| `remote-audit.db` | Local audit log for SSH terminal/remote sessions (`omgui-remote/src/audit.rs`). |
| `omp/` | App-managed helper files for omp sessions (e.g. a temporary memory-off config and appended system-prompt files, `omgui-harness/src/omp/session.rs`). omp's own real settings stay in omp's own store. |
| `updates/` | Staged update payloads (`updates/versions/app/active.json` records the active and previous managed app version). Managed builds are kept side by side here (`omgui-updater/src/service.rs`). |

Files are written atomically (temp file + rename) where it matters (`omgui-util/src/fs.rs`), and SQLite is used for tables that benefit from it. **Back up the whole `<data>` folder while the app is closed** for a consistent snapshot.

## Identity and credentials

- **Node identity.** Each install has one Ed25519 node keypair. The private key is stored in the OS keychain when usable (entry `omgui` / `node-key`); otherwise in `<data>/node.key` with `0600` permissions on Unix and a current-user-only DACL on Windows. If neither works, the app falls back to a temporary in-memory key for that run and warns (the peer identity changes on restart). See `omgui-trust/src/key.rs` and `private_file.rs`.
- **Provider credentials** (model provider sign-ins for omp, Claude, Codex, etc.) are *not* stored by this app. Each harness keeps its own credentials in its own store, and the app only records a description of each stored sign-in row (`omgui-settings/src/models/login.rs`, `Credential` never holds the credential). Signing out invokes the harness's own logout path.
- **SSH.** Private SSH keys are never read; authentication goes through `ssh-agent` (`omgui-util/src/ssh.rs`, `omgui-remote/src/service.rs`). Host keys are verified against your user `~/.ssh/known_hosts` plus system known_hosts, and the app writes *only* to the user file, and only after you accept the host key prompt.
- **Secrets in config.toml.** A few optional values are stored in clear text in `config.toml`: an `updater.github_token` if you add one, and MCP server `env`/`headers` values. Treat that file as sensitive; avoid pasting tokens you would not put in a plain-text file.
- **Sign-out.** Signing out of a provider removes that stored sign-in row. Signing out of the built-in Tailscale mode stops the embedded node and removes its state under `node/tsnet` (this removal is part of the pending live verification, issue #635 check M14).

## What leaves the machine

The app itself sends no telemetry and no analytics. It does connect to destinations you configure — model providers, MCP endpoints, update feeds, peers you grant to, and remote SSH hosts — and each destination can see the traffic you send it:

- **Model providers**: prompts, context, and tool results in a session go to the model provider you configured for that harness (for example an OMP provider or a Claude/Codex account). That provider sees that content under its own terms; the app does not encrypt or anonymize it for the provider.
- **MCP servers**: a stdio server runs as a local subprocess; an HTTP server you configure receives the tool calls and data the harness sends it.
- **Browser surfaces**: opening a browser surface loads the page in the app's own Chrome/Chromium instance, which fetches the site and its resources from your machine.
- **SSH hosts**: the commands and files you exchange with a remote host are sent there and run under the remote account, so the remote host can see them.
- **LAN discovery** (default on): the app announces itself on the local subnet with mDNS so other instances can find it. The announcement carries the node name, public key, and TCP port. Nothing is routed through a cloud service, and there is no central server.
- **Sharing**: only when you issue a grant does another node receive session patches, folder file contents, sandbox access, or surface streams for the granted scope (see [permissions.md](permissions.md)). Everything is end-to-end encrypted between the two nodes (TLS 1.3); Tailscale traffic (if you use that mode) rides your existing tailnet.
- **Updates**: the updater contacts GitHub or npm feeds to check for versions and download staged payloads. It does not upload anything from your sessions.
- **Audit log**: SSH activity records stay local in `remote-audit.db`.

## Backup and migration

- **Backup** the `<data>` folder while the app is closed. The sessions, projects, profiles, grants, peers and audit data are all inside it.
- **Identity caveat**: the node key normally lives in the OS keychain, not in the data folder. Copying `<data>` to a new machine migrates your sessions, grants, profiles, and settings but **not** the keychain identity; the new machine generates a new node identity. If the keychain was already unavailable and the `node.key` fallback was in use, copy that file to carry the identity over. Otherwise, don't manufacture a `node.key` to migrate — treat the new machine as a new node and re-pair explicitly (add it by public key and re-issue grants). Peers will see the new machine as a new node.
- **Import/export**: sessions can be exported to harness-native formats and imported back (`omgui-session/src/library.rs`) — useful for moving conversations between machines or tools.
- **Schema versioning**: config and session formats are versioned. Older app versions cannot necessarily read data written by a newer one, and a rollback of the app (see [updates.md](updates.md)) does **not** restore a previous snapshot of your data. Keep a backup before major jumps.
- **Profiles and themes** are portable folders; copy them as-is.

## Removing data

- **A session** deleted from the session list removes its folder under `sessions/`.
- **A project** deleted removes its `projects/<name>.json` and ideas file.
- **A profile or theme** removed deletes its folder under `profiles/` / `themes/`; the app names dependent items (e.g. themes that extend a deleted theme) before you confirm.
- **Sign-outs** (providers, built-in Tailscale) remove the stored sign-in state as described above.
- **Binaries vs data**: the app, `omgui-sandbox-stub` and `omgui-netd` are separate programs. Uninstalling the binaries (deleting the archive contents) leaves `<data>` untouched. To remove all app data, delete the `<data>` folder and the keychain entry (or the `node.key` fallback) after quitting the app.

## Related

- [Permissions and trust](permissions.md) — who can see and do what.
- [User guide](user-guide.md) — how to use the features that store data.
- [Troubleshooting](troubleshooting.md) — help with startup, sign-in, and updater issues.
- [Updates](updates.md) — what updating and rollback do to your data.
- [README](README.md) — index of the documentation.
