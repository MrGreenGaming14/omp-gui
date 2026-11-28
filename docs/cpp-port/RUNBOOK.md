# C++ rewrite execution runbook

How `CPP_PORT:` issues are claimed, worked and merged into `cpp-refactor`. Porting rules are in [RECIPE.md](RECIPE.md).

`cpp-refactor` is C++ only since the cutover (#410): it has no `crates/`, `Cargo.toml` or `Cargo.lock`. The Rust app the issues port lives on `origin/main`. Below, `$INT` is the integration worktree (a checkout of `cpp-refactor`) and `$RUST` a read-only checkout of `origin/main`.

1. **Prerequisites.** Install the apt line from the README (RECIPE.md, "C++ dependency map") and rustup (the vendored `iroh_ffi` and `biscuit_ffi` forks are prebuilt with cargo). Authenticate `gh` as `Sweet-Rice`. Clone the repo, check out `cpp-refactor` into `$INT`, and add `$RUST` with `git -C $INT worktree add --detach $RUST origin/main`.
2. **Scheduler.** An eval Python cell with a fixed set of `agent()` handles, **at most 5 live**.
   - Ready set: open `cpp-port` issues whose `## Depends on` issues are all closed. Find them with `gh issue list --label cpp-port --state open --json number,title,body,assignees` and `gh issue view` for each dependency.
   - Skip issues that already have an assignee.
   - Start ready issues in ascending issue number.
3. **Claim issue `N`, before spawning its agent:**
   - `gh issue edit N --add-assignee Sweet-Rice --add-label "In Progress"`
   - `gh issue comment N --body "Claimed: working on branch cpp-port/issue-N-<slug>."`
   - `git -C $INT worktree add $INT-N -b cpp-port/issue-N-<slug> cpp-refactor`
4. **Issue agent.** Use `agent()` (default `task` agent) with label `issue-N`. The prompt contains:
   - the issue body;
   - `docs/cpp-port/RECIPE.md`;
   - the worktree path and the `$RUST` path;
   - this rule: "Split into file-disjoint sub-slices with the `task` tool when that helps (for example parser vs. transport vs. tests); you own integration. Run only your own targets. Commit on your branch and reply with the SHA and the checks you ran."
5. **When an agent finishes:**
   1. Merge: `git -C $INT merge --no-ff cpp-port/issue-N-<slug>`. On conflicts, resolve mechanical ones directly. Otherwise spawn an agent on the branch with the conflict text.
   2. Gate: `cmake -S cpp -B build -G Ninja && cmake --build build && ctest --test-dir build` in `$INT`.
   3. Push: `git -C $INT push origin cpp-refactor`.
   4. Close: `gh issue comment N --body "Done in <sha> on cpp-refactor. Checks: <list>"`, `gh issue edit N --remove-label "In Progress"`, `gh issue close N`.
   5. Tick the issue on the tracking issue, remove the issue worktree, then refill from the ready set.
6. **On failure** of the agent or the gate:
   - Comment the failure on the issue and retry once with a new agent given the failure text.
   - If the retry also fails: `gh issue edit N --remove-assignee Sweet-Rice --remove-label "In Progress"`, comment `Blocked: <reason>`, and continue. Issues that depend on it stay blocked.
7. **If builds run out of memory:** lower the cap to 3 live issues and set `CMAKE_BUILD_PARALLEL_LEVEL=4`.
