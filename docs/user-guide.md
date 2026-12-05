# Workspace guide

[Documentation home](README.md) · [First run](first-run.md)

## Projects, sessions and history

- Use the folder picker to set the working folder for new chats. To keep related sessions together, use **+** beside **Projects** in the sidebar, or open an existing project from the list. A project groups sessions and can have its own folder, instructions and ideas. Changing the workspace folder is not a way to move a running harness. Deleting a project removes its project settings and leaves its sessions outside any project.
- Start a **New session** with Ctrl/Cmd+N. Use the sidebar search, **Pinned** and **Recents** to find and reopen a conversation; use **Pin session** in the palette to keep one handy. On a project page, **OMP terminal history** lists matching saved terminal conversations when available. Open a row to import it into the project. Its **Delete** action deletes the terminal conversation, not just a shortcut to it.
- Use the **Session tree** tile to navigate related conversations. **Fork session** starts a separate branch; **Rewind** on a user message goes back to an earlier point. Read the rewind dialog before confirming; don't rely on a conversation rewind to reverse external changes. **Import native session…** and **Export session as native file** are for supported harness formats, not general transcript conversion. See [Data and backups](data.md) before deleting or moving history.

## Approvals and declines

A request that needs your input appears as a card in chat. For a tool approval, review the command or change before choosing **Allow once**, **Allow for this session** (only when offered), or **Deny**. You can add a reason when declining. Denying answers the request without authorizing it; it does not undo earlier work or necessarily stop the turn. For plan review, use **Reject** to decline the plan. Questions and forms have their own reply controls.

When a decision card has focus, number keys pick an option and Enter confirms. Esc can deny a focused approval or reject a focused plan; outside a prompt it may close a UI layer or interrupt the turn. If you leave a session running unattended, review **Unattended prompt settings** rather than assuming it will time out. The [permissions guide](permissions.md) explains harness approval modes and other trust boundaries.

## Agents and Background Jobs

Use **Open Agents tab** (Alt+A) for the current session's subagents. Open **Details** where shown for information the harness reports, such as tool activity or usage; a missing field is not a zero. **Open** switches to a child session when available; **Transcript** opens an available read-only transcript in a separate window. **Detach**, when offered on a child run, keeps that child session open when its parent closes. This is different from moving the tile to another window.

Use **Open Background Jobs tab** for shell jobs reported by the active session. Expand a row to see available output, and check its status and exit code rather than assuming output means success. **Stop** and **Cancel** appear only when the job offers a stop path; cancelling a shell job can interrupt the turn that runs it. Neither tile is a list of every process on your computer.

## Jams

Put the word `jammin` in a prompt to start a **jam** for that session. It is highlighted while you type. A jam gives the session, every agent it delegates to (at any depth) and you one shared board. Agents read it and post to it with the `board_*` tools, so they can see each other's work without sending messages up and down the delegation tree. The **Jam** chip in the composer bar shows the most urgent thing first: approvals waiting, then unread posts and mentions of you. Click it to go where you're needed, or use its menu (**Open board**, **Next mention**, **Open graph**, **Mark all read**). In the palette, use **Open Jam board** or **Open Jam graph**.

The **Jam** tile has two views, **Board** and **Graph** (Ctrl+1 and Ctrl+2 while the tile has focus). The header above them shows the saved config, the run's state and progress, and **Pause**, **Resume** or **Run again**, and **Cancel run**.

Use the permissions picker in the **Jam** tile header: **Ask first** asks before running unapproved programs or app actions that change things; **Auto agents** allows those app actions but still asks about unapproved programs; **Full access** allows both and releases programs already waiting for approval. The selection applies immediately to this jam and becomes the default for new jams. Each member's own harness tools still follow its chat permissions.

**Board.** Channels are listed on the left; a lock marks a private channel, which only its members and you can see. Use **+** to create one. Posts show only their title until you open them; opening a post marks it read and shows its content and replies, with a line above the replies you haven't seen. Press N for a new post, Ctrl+Enter to send, and Esc to close without losing the draft. You can reply, edit your own posts, copy a link and delete. **Unread** and **Mentions me** filter the list. Write `@name` to mention a member. A reply or mention pings that agent: an idle agent is woken, and a busy agent gets all its pings in one message when its turn ends, so a running tool is never interrupted. On a wide tile, the members are listed on the right, grouped by state (error, waiting on input, working, idle, done) with their status line; click one to open its session, show it in the graph or mention it.

**Graph.** To reuse a multi-agent setup, save a graph as `.omp/jams/<name>.toml` in the project, or in `jams/` in the app data folder to use it everywhere. Pick it in the config list at the top of the tile, or send `jammin <name> key=value`. A jam has one live run at a time: picking another config asks before it cancels the current run, and an agent can't start a second one. A graph lists agent nodes (an agent definition from `.omp/agents`, a prompt template and the outcomes it may report), the edges that follow each outcome, `for_each` fan-out, `after` joins and `max_visits` limits on loops. A node can also run another graph that declares an `[interface]`. Each agent node finishes by calling `jam_done`; if it doesn't, it's asked once and then marked failed. The app checks the graph before running it and points at the node or edge with a problem. Graph agent nodes run as read-only omp sessions. A run continues after you restart the app, without running finished nodes again.

The graph is drawn with each node's state, outcome and visit count; switch to **Outline** for a list. Click a node to see its details, its session and its posts; the side pane also lists what needs you and recent activity. Graphs can change while they run. On a bare `jammin`, the lead session can write a graph for the task with `jam_graph_write` and revise it as the work goes. Use **Edit graph** to add agents or programs, connect nodes (select a node, press C, click the target, then pick the outcome) and delete, then **Apply** (Ctrl+S). Applying keeps finished and running nodes as they are, stops running nodes you removed, and starts new nodes whose inputs are already done. Only you and the lead session can change a graph; the agents it starts can only read it.

A node can run a program instead of an agent, so the next step depends on a deterministic check such as a test run. Set `run = ["cargo", "test"]` (arguments, no shell) or `run = "make check"` (a shell command), list its `outcomes`, and map exit codes with `exit = { "0" = "pass", "*" = "fail" }`. By default, exit code 0 gives the first outcome and any other code gives the second. A program can instead print a JSON line such as `{"outcome": "fail", "summary": "…"}` as its last output line. The program runs in the session's folder with `JAM_*` environment variables for the run's arguments and earlier results, and its outcome and output are posted to the board. Unless the jam has **Full access**, a program needs approval for its exact command and folder. Commands you add or change yourself and then apply count as approved. Any other command waits on its node with **Approve and run** and **Deny**; denying ends the node with the outcome `denied`, which an edge can branch on.

## Layout and shortcuts

Open a tile through the command palette (for example, **Open Files tab**, **Open Diff tab** or **Open Terminal tab**) or the **Add tile** (+) menu. Group tiles as tabs or split the focused pane with **Split pane left**, **right**, **up** or **down** (Ctrl/Cmd+Left, Right, Up or Down), drag tabs to rearrange them, and resize split panes with their divider. Use **Open in a window** to move a tile into a separate window and **Reattach** to put it back. If layout editing is locked, use **Unlock tile layout** in the palette. **Reset layout** restores the default arrangement for the current profile. For custom panels rather than built-in tiles, see the [scripted tile reference](tiles.md).

Ctrl/Cmd means Ctrl on Windows and Linux, Cmd on macOS. Open **Keyboard shortcuts** with Ctrl/Cmd+/ for the list in your build.

| Shortcut | Action |
| --- | --- |
| Ctrl/Cmd+K | Open the command palette; use Up/Down, Enter and Esc to navigate, run or close it. |
| Ctrl/Cmd+N | Start a new session. |
| Ctrl+Tab / Ctrl+Shift+Tab | Go to the next / previous sidebar session. |
| Ctrl/Cmd+Shift+F | Focus sidebar session search. |
| Ctrl/Cmd+L | Focus the composer. |
| Ctrl/Cmd+B | Toggle the dock. |
| Enter / Shift+Enter in the composer | Send / insert a newline. |

## Next-prompt prediction

After a turn finishes in the session you're viewing, a small model (OMP's `@smol` role) guesses your next message, and the empty composer shows it in place of the placeholder. **Tab** or **→** inserts it without sending; **Esc** dismisses it. Typing the start of it shows the rest as ghost text. Each finished turn makes one extra small-model request; turn it off with **Predict my next prompt** in **Settings → General**. **Prediction alternatives** (off by default) asks for up to four different guesses, most likely first: a draft shows the first one it begins, and after inserting one, **Tab** swaps in the next (the composer shows how many more there are).

## Files and Surfaces

- **Files** browses the working folder. Open a text file in the editor and save with Ctrl/Cmd+S. Text files over 1 MiB are read-only; binary files and files over 8 MiB don't get a text view. If the disk file changes while you have edits, choose **Reload** or **Keep mine**. Save or discard explicitly when closing an edited file.
- **Open document surface** opens the Surfaces launcher. Use the **Document** section to choose a PDF, XLSX/XLSM, DOCX, PPTX, PNG, JPEG, GIF, WebP or BMP file. This is a viewer, not an Office editor; documents are rendered inside the app for local scrolling and zoom. File changes can reload an open document. Supported file links in chat or the Files tile open in Surfaces; HTML files can open in the browser when available.
- **Open browser surface** opens the launcher's **Browser** section. Enter a URL and choose **Open**. This uses Chrome or Chromium detected by the app, not an existing personal browser tab. The launcher reports when no browser is found. **Headless screencast** is available with a detected browser; **Headed on a virtual display** requires the virtual-display prerequisites and is disabled if unavailable.
- The launcher also offers **VM or desktop (VNC)** for a reachable VNC server you already have, and **From MCP servers** for servers that declare a surface. Neither creates a VM. Session-owned surfaces follow the session they were opened for. Pixel surfaces do not expose page contents as screen-reader text.

## Settings, profiles and themes

Use **Settings** for app-wide choices: **General**, **Peers & sharing**, **Harnesses**, **Interop**, and **Updates**. **Configs** shows harness-oriented pages such as model roles, agents, skills, rules and **Tools & MCP**. Use **Appearance settings** for the current profile's theme and visual overrides, and **Profiles settings** to manage layouts, appearance, buttons and scripted tiles as a set. Profiles are workspace setups, not separate accounts or session backups.

Try a theme by saving `harbor.toml` in the [themes folder](themes.md#where-theme-files-live):

```toml
base = "dark"
name = "Harbor"

[color]
accent = "#8ac7ff"
```

After the theme list refreshes, choose **Theme: Harbor** in the palette. If the profile already overrides the accent, reset that override in **Appearance** to see the file's value. **Export resolved theme** saves a theme with the current resolved values. See [Themes](themes.md) for the full schema and theme assets.

### Try a harmless shell button and its import prompt

1. In the palette, run **Profiles settings**. In **New profile**, enter `Button demo` in **Profile name…** and click **New from current**. Click **Switch** on the new row; creating the copy does not activate it.
2. Run **Open Buttons tab** in the palette. Click **New button**, enter `Print hello` in **Label**, and select **Steps**. Type the single step below in the empty field and press Enter or click **+**. Valid edits save automatically. To place the button in the top bar, use **Bar id** `hello-bar`, select **Topbar**, click **Add bar**, then check `hello-bar` in **Bar membership**. The bar is optional: the palette offers **Button: Print hello** either way.

   ```text
   shell: echo Hello from OMGUI
   ```

3. Click **Test run**. Expect the notice `Hello from OMGUI`. This uses the workspace folder and the host shell (`cmd` on Windows, `sh` elsewhere); it only prints text. Button shell actions do not go through a harness's normal tool approval card.
4. With `Button demo` active, run **Export profile…** (or **Export…** in **Profiles**) and save the `.omgui-profile` archive. Run **Import profile…** (or **Import…** in **Profiles**), choose that archive and click **Switch now** in the import notice. Importing doesn't execute the button. Review any other controls inherited from the original profile before running them.
5. Invoke **Button: Print hello** in the imported profile. In **Approve imported script**, confirm that **Shell command** shows `echo Hello from OMGUI`. **Cancel** stops this run. **Run once** runs it and asks again the next time. **Trust this code** remembers approval for that button's exact source, including future commands or prompts it generates; editing the step changes what is trusted. To see both paths, choose **Run once**, invoke the button again, choose **Trust this code**, then invoke it once more and expect the output without another prompt. Skip the trust step for code you don't intend to approve persistently.

Imported buttons ask before untrusted code runs shell commands or sends prompts; this is not a blanket lock on all button actions. Imported scripted tiles have a separate enable step and effect approvals; see [scripted tile trust](tiles.md#trust). Only import controls you can review. A profile archive is not an export of your session history or instance state.

## Tools and MCP

Open **Show tools** or **Configs → Tools & MCP**. **Built in** shows app tools and harness tools where the harness reports them. **MCP servers** lists registered servers, their status and tools. Use **Add MCP server** for a **stdio** command or an **HTTP** URL, or **Import MCP servers from .claude, .cursor, .codex** to review discovered entries before importing. Only register trusted commands or URLs: a stdio server starts a local program. Tool toggles have a project selection; availability in a session still depends on what the harness accepts. See the [OMP tools bridge](omp-tools-bridge.md) for how compatible non-OMP harnesses can use selected OMP tools, and its limits. Installed language servers and debug adapters are still required for the tools that use them.

## Accessibility limits

Use the palette and shortcut list for keyboard navigation; Tab and Shift+Tab cycle text fields, not every button. The current iced UI does not expose an accessibility tree to screen readers. Tooltips are hover-only, and terminal and pixel-surface input can require clicking the view. In **Appearance**, set **Reduce motion** to **System**, **On** or **Off**; it is app-wide. You can also use **Bigger text**, **Smaller text** or **Reset text size** in the palette. See [Accessibility](accessibility.md) for the current coverage and keyboard details.
