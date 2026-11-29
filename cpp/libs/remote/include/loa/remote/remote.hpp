#pragma once

// Remote hosts: SSH targets from the app's config, reached over libssh with ssh-agent
// authentication only, checked against known_hosts, and offered to agents as the `remote_bash`
// and `remote_file` tools (host tools or a loopback MCP server). Every action is limited per
// host, may need the user's approval, and leaves an audit row.

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <variant>
#include <vector>

#include "loa/contracts/harness.hpp"
#include "loa/contracts/tools.hpp"
#include "loa/runtime/error.hpp"
#include "loa/runtime/json.hpp"
#include "loa/settings/settings.hpp"

namespace loa::runtime {
class Db;
} // namespace loa::runtime
namespace loa::mcp {
class ToolSetMcpHttp;
}

namespace loa::remote {

namespace fs = std::filesystem;
using RemoteHost = settings::RemoteHost;

inline constexpr std::string_view SERVER_NAME = "remote"; // MCP server name
inline constexpr std::string_view REMOTE_BASH = "remote_bash";
inline constexpr std::string_view REMOTE_FILE = "remote_file";
inline constexpr std::string_view TERMINAL_SESSION = "terminal"; // session id of user opened terminals
inline constexpr std::size_t MAX_JUMPS = 16;                     // the longest ProxyJump chain followed

// ---- hosts.cpp: ssh config, resolution, limits ------------------------------------------------

// What `ssh -G` reports for one hop.
struct ResolvedHost {
    std::string hostname, user;
    std::uint16_t port = 0;
    std::optional<std::string> proxy_jump, identity_agent;
    friend bool operator==(const ResolvedHost&, const ResolvedHost&) = default;
};

// Concrete `Host` aliases of an ssh config and its includes, lowercased, in file order.
[[nodiscard]] std::vector<std::string> ssh_aliases(const fs::path& config);
// `*` and `?` glob match, as OpenSSH's `match_pattern`.
[[nodiscard]] bool wildcard_match(std::string_view pattern, std::string_view text) noexcept;
// How a host name becomes a hop, like `ssh [-l user] [-p port] host`.
using Resolver = std::function<Result<ResolvedHost>(std::string_view host, std::optional<std::string_view> user, std::optional<std::uint16_t> port)>;
// `ssh -G -F config`: the user's OpenSSH client evaluates the config, `Match` blocks included.
[[nodiscard]] Resolver openssh_resolver(fs::path config, fs::path program = "ssh");

// One SSH hop. `agent`: none uses the app's default socket; an empty path is `IdentityAgent none`.
struct Endpoint {
    std::string alias, hostname;
    std::uint16_t port = 22;
    std::string user;
    std::optional<fs::path> agent;
    friend bool operator==(const Endpoint&, const Endpoint&) = default;
};

// What the agent may do on one host. All checks run before a byte is sent.
struct HostLimits {
    std::vector<std::string> allowed_paths; // absolute prefixes; empty allows no file access, `/` all
    bool read_only = false;                 // refuse writes, edits and commands
    bool commands = true;                   // whether `remote_bash` may run at all
    bool auto_approve_writes = false, auto_approve_commands = false;
    std::size_t max_output_bytes = 256 * 1024; // per stream
    std::uint64_t max_file_bytes = 8 * 1024 * 1024;
    std::uint64_t default_timeout_secs = 120, max_timeout_secs = 3600;
    friend bool operator==(const HostLimits&, const HostLimits&) = default;
};

// Lexically normalizes an absolute POSIX path; refuses relative paths and NUL.
[[nodiscard]] Result<std::string> normalize(std::string_view path);
// Whether normalized `path` is `prefix` or below it.
[[nodiscard]] bool within(std::string_view path, std::string_view prefix) noexcept;

struct Host {
    std::string name;
    Endpoint target;
    std::vector<Endpoint> jumps; // ProxyJump hops in connection order
    HostLimits limits;
    friend bool operator==(const Host&, const Host&) = default;
};

// Resolves one config entry; its own user, port and ProxyJump win. Cycles and chains deeper
// than `MAX_JUMPS` are errors.
[[nodiscard]] Result<Host> resolve_host(std::string_view name, const RemoteHost& entry, const Resolver& resolver);
// A new entry for an ssh config alias; limits start closed (read only, no paths, no commands).
[[nodiscard]] RemoteHost entry_for_alias(std::string_view alias);

// ---- hosts.cpp: known_hosts --------------------------------------------------------------------

// An SSH public key or certificate in wire (blob) form.
struct PublicKey {
    std::string type, blob;
    [[nodiscard]] static std::optional<PublicKey> from_openssh(std::string_view line); // `type base64 [comment]`
    [[nodiscard]] static std::optional<PublicKey> from_blob(std::string blob);
    [[nodiscard]] bool is_certificate() const noexcept;
    [[nodiscard]] std::string to_openssh() const;
    [[nodiscard]] std::string algorithm() const; // `ssh-ed25519` for an ed25519 certificate too
    [[nodiscard]] PublicKey key_data() const;    // the certified key of a certificate, else this key
    friend bool operator==(const PublicKey&, const PublicKey&) = default;
};
// `host` on port 22, else `[host]:port`.
[[nodiscard]] std::string host_name(std::string_view hostname, std::uint16_t port);
// `SHA256:…`, as `ssh-keygen -l` prints it.
[[nodiscard]] std::string fingerprint(const PublicKey& key);

struct KnownKey {
    fs::path file;
    std::size_t line = 0;
    std::string key_type, fingerprint;
    friend bool operator==(const KnownKey&, const KnownKey&) = default;
};

// `changed`: keys are on file but none matches (`previous`); `revoked`: never connect or prompt.
struct HostKeyStatus {
    enum class Kind { trusted, revoked, unknown, changed };
    Kind kind = Kind::unknown;
    std::optional<KnownKey> entry;
    std::vector<KnownKey> previous;
    friend bool operator==(const HostKeyStatus&, const HostKeyStatus&) = default;
};

// known_hosts files (hashed names, patterns, `[host]:port`, `@cert-authority`, `@revoked`),
// re-read on every check; accepted keys are appended to `write_to`.
class KnownHosts {
  public:
    KnownHosts(std::vector<fs::path> files, fs::path write_to) : files_(std::move(files)), write_to_(std::move(write_to)) {}
    [[nodiscard]] Result<HostKeyStatus> check(std::string_view hostname, std::uint16_t port, const PublicKey& presented) const;
    [[nodiscard]] Result<> add(std::string_view hostname, std::uint16_t port, const PublicKey& key) const;

  private:
    std::vector<fs::path> files_;
    fs::path write_to_;
    mutable std::mutex write_lock_;
};

// ---- service.cpp: approvals and host key prompts -----------------------------------------------

enum class Action { read, write, list, edit, command, terminal };
enum class Outcome { ok, error, refused, denied, cancelled, timed_out }; // ok includes a non-zero exit
[[nodiscard]] std::string_view to_string(Action action) noexcept;
[[nodiscard]] std::string_view to_string(Outcome outcome) noexcept;

// An unknown or changed (`previous` non-empty) host key presented while connecting to `host`.
struct HostKeyPrompt {
    std::string host, hostname;
    std::uint16_t port = 22;
    std::string key_type, fingerprint;
    std::vector<KnownKey> previous;
    friend bool operator==(const HostKeyPrompt&, const HostKeyPrompt&) = default;
};

// A write or command waiting for the user.
struct ApprovalRequest {
    std::string session_id, host;
    Action action = Action::command;
    std::string target, detail; // path or command; byte count, edit preview or working directory
    friend bool operator==(const ApprovalRequest&, const ApprovalRequest&) = default;
};

enum class Approval { allow_once, allow_session, deny };
// Maps a decision answer (`loa::core::answer`) to an approval.
[[nodiscard]] std::optional<Approval> approval_from_answer(std::string_view answer);

using Prompt = std::variant<HostKeyPrompt, ApprovalRequest>;
struct PromptView {
    std::uint64_t id = 0;
    Prompt prompt;
    friend bool operator==(const PromptView&, const PromptView&) = default;
};

// Questions for the user, parked until answered by id; a question whose caller gives up (its
// stop token fires) leaves by itself. Sinks run on the thread that changed the queue.
class PromptQueue {
  public:
    void on_change(std::function<void()> sink);
    [[nodiscard]] std::vector<PromptView> pending() const;
    // False when `id` isn't waiting or takes the other answer type.
    bool answer(std::uint64_t id, bool trust);
    bool answer(std::uint64_t id, Approval approval, std::optional<std::string> reason = {});
    void deny_session(std::string_view session_id); // it ended

    // Blocking asks; a stop is `deny` / untrusted.
    [[nodiscard]] bool decide(HostKeyPrompt prompt, std::stop_token stop);
    [[nodiscard]] std::pair<Approval, std::optional<std::string>> approve(ApprovalRequest request, std::stop_token stop);

  private:
    struct Slot;
    std::shared_ptr<Slot> ask(Prompt prompt, std::stop_token stop);
    void changed(std::unique_lock<std::mutex>& lock);
    mutable std::mutex mu_;
    std::condition_variable_any cv_;
    std::uint64_t next_ = 0;
    std::map<std::uint64_t, std::pair<Prompt, std::shared_ptr<Slot>>> pending_;
    std::vector<std::function<void()>> sinks_;
};

// ---- audit.cpp ---------------------------------------------------------------------------------

using Time = std::chrono::system_clock::time_point;

struct AuditRecord {
    std::int64_t id = 0; // assigned on insert
    Time at;             // millisecond precision
    std::string host, session_id;
    Action action = Action::read;
    std::string target;
    Outcome outcome = Outcome::ok;
    std::string detail; // exit status, error text, refusal reason, byte counts
    friend bool operator==(const AuditRecord&, const AuditRecord&) = default;
};

// Rows come newest first, at most `limit` (0 means 200).
struct AuditQuery {
    std::optional<std::string> host, session_id;
    std::optional<Action> action;
    std::optional<Outcome> outcome;
    std::optional<Time> since, until;
    std::optional<std::int64_t> before_id; // paging backwards
    std::size_t limit = 0;
};

// The `remote_audit` table of an SQLite database (":memory:" works). Thread-safe.
class Audit {
  public:
    [[nodiscard]] static Result<std::shared_ptr<Audit>> open(const fs::path& path);
    [[nodiscard]] Result<std::int64_t> record(AuditRecord r);
    [[nodiscard]] Result<std::vector<AuditRecord>> query(const AuditQuery& q) const;
    ~Audit();

  private:
    explicit Audit(std::unique_ptr<runtime::Db> db);
    mutable std::mutex mu_;
    std::unique_ptr<runtime::Db> db_;
};

// ---- ssh.cpp: connections, commands, files, shells ---------------------------------------------

struct ExecOutput {
    std::string out, err; // lossy UTF-8, capped; `*_dropped` count bytes past the cap
    std::optional<std::uint32_t> exit_status;
    std::optional<std::string> exit_signal;
    std::uint64_t out_dropped = 0, err_dropped = 0;
    enum class End { exited, timed_out, cancelled } end = End::exited;
    [[nodiscard]] runtime::json::Value to_json() const;
    friend bool operator==(const ExecOutput&, const ExecOutput&) = default;
};

// One open file operation's result; `path` is the real path acted on.
struct FileOutput {
    std::string op, path;
    std::string content, encoding; // read: `utf8` or `base64`
    runtime::json::Array entries;  // list: {name, kind, size, mtime, permissions}
    std::uint64_t bytes = 0;       // read: size; write/edit: bytes written
    bool atomic = false;           // write/edit: renamed over the target, else rewritten in place
    [[nodiscard]] runtime::json::Value to_json() const;
};

struct ReadOp {};
struct ListOp {};
struct WriteOp {
    std::string content;
};
struct EditOp { // replace the one occurrence of `old_text`
    std::string old_text, new_text;
};
using FileOp = std::variant<ReadOp, ListOp, WriteOp, EditOp>;

// Replaces the one occurrence of `old_text` in `text`.
[[nodiscard]] Result<std::string> apply_edit(std::string_view text, std::string_view old_text, std::string_view new_text);

// An interactive login shell (PTY) for the terminal pane; limits don't apply. Thread-safe: one
// thread may read while another writes.
class Shell {
  public:
    struct Channel;
    explicit Shell(std::shared_ptr<Channel> c) : c_(std::move(c)) {}
    ~Shell();
    // Output (none after `timeout`); empty with `closed()` once the shell ended.
    [[nodiscard]] std::optional<std::string> read_for(std::chrono::milliseconds timeout);
    [[nodiscard]] bool closed() const;
    [[nodiscard]] std::optional<std::uint32_t> exit_status() const;
    [[nodiscard]] Result<> write(std::string_view bytes);
    [[nodiscard]] Result<> resize(std::uint16_t cols, std::uint16_t rows);
    [[nodiscard]] Result<> close(); // hangs up

  private:
    std::shared_ptr<Channel> c_;
};

struct ServiceConfig {
    std::vector<fs::path> known_hosts;
    fs::path known_hosts_write;          // accepted host keys are appended here
    std::optional<fs::path> agent;       // default agent socket (normally `SSH_AUTH_SOCK`)
    std::chrono::milliseconds connect_timeout{20'000};
    std::chrono::milliseconds keepalive{30'000};
    // `~/.ssh/known_hosts`, `known_hosts2`, the system `ssh_known_hosts` (`%ProgramData%\ssh` on
    // Windows, else `/etc/ssh`) and `SSH_AUTH_SOCK` (Windows: the OpenSSH agent pipe).
    [[nodiscard]] static ServiceConfig from_home(const fs::path& home);
};

// The `remote` tools' logic, shared by every session. Calls block. Thread-safe.
class Service {
  public:
    struct Pool;
    Service(std::shared_ptr<Audit> audit, ServiceConfig config);
    ~Service();

    [[nodiscard]] PromptQueue& prompts() noexcept { return prompts_; }
    [[nodiscard]] Audit& audit() noexcept { return *audit_; }
    void set_hosts(std::vector<Host> hosts); // e.g. after the config changed
    [[nodiscard]] std::optional<Host> host(const std::string& name) const;
    void disconnect(const std::string& host);
    void end_session(std::string_view session_id); // forgets its "allow for session" answers

    // `remote_bash`; the timeout is capped by the host's `max_timeout_secs`.
    [[nodiscard]] Result<ExecOutput> bash(std::string_view session, const std::string& host, const std::string& command,
                                          std::optional<std::string> cwd, std::optional<std::uint64_t> timeout_secs, std::stop_token stop);
    // `remote_file`.
    [[nodiscard]] Result<FileOutput> file(std::string_view session, const std::string& host, const std::string& path, FileOp op,
                                          std::stop_token stop);
    // A login shell; host keys are checked, limits and approvals don't apply. Audited under `TERMINAL_SESSION`.
    [[nodiscard]] Result<std::shared_ptr<Shell>> open_shell(const std::string& host, std::uint16_t cols, std::uint16_t rows);

  private:
    Result<> approve(std::string_view session, const Host& host, Action action, std::string_view target, std::string detail, std::stop_token stop);
    template <typename T> Result<T> audited(std::string_view session, std::string_view host, Action action, std::string_view target, Result<T> r);

    std::shared_ptr<Audit> audit_;
    PromptQueue prompts_;
    std::unique_ptr<Pool> pool_;
    mutable std::mutex mu_;
    std::map<std::string, Host> hosts_;
    std::set<std::tuple<std::string, std::string, bool>> grants_; // (session, host, commands?)
};

// Both tools over `service`, as host tools (and through `RemoteHttp` over MCP). A call blocks the
// calling thread until the host answers.
[[nodiscard]] std::vector<contracts::ToolSpec> tools(std::shared_ptr<Service> service);

// The tools on loopback streamable HTTP for harnesses that connect to MCP servers themselves.
// Each session gets its own bearer token naming the session; unknown tokens get 401.
class RemoteHttp {
  public:
    [[nodiscard]] static Result<RemoteHttp> start(std::vector<contracts::ToolSpec> tools);
    RemoteHttp(RemoteHttp&&) noexcept;
    RemoteHttp& operator=(RemoteHttp&&) noexcept;
    ~RemoteHttp();
    [[nodiscard]] const std::string& url() const noexcept { return url_; } // `http://127.0.0.1:<port>/mcp`
    // The `remote` server spec for one session with a new token; older tokens stay valid until `forget`.
    [[nodiscard]] contracts::McpServerSpec session_spec(std::string_view session_id) const;
    void forget(std::string_view session_id) const;
    void shutdown();

    struct Tokens {
        std::mutex mu;
        std::map<std::string, std::string> by_token;
    };

  private:
    RemoteHttp(std::unique_ptr<mcp::ToolSetMcpHttp> server, std::shared_ptr<Tokens> tokens, std::string url);
    std::unique_ptr<mcp::ToolSetMcpHttp> server_;
    std::shared_ptr<Tokens> tokens_;
    std::string url_;
};

} // namespace loa::remote
