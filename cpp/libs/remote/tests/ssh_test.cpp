// The service against a loopback sshd: commands, files, shells, host keys, approvals, limits.

#include <asio.hpp>

#include "fixture.hpp"

#define NEED_SSHD                                                                                                                          \
    if (!sshd_path()) {                                                                                                                    \
        MESSAGE("skipped: no sshd");                                                                                                       \
        return;                                                                                                                            \
    }

TEST_CASE("no private key loading in the sources") {
    for (const auto& entry : fs::directory_iterator(LOA_REMOTE_SRC_DIR)) {
        const auto text = slurp(entry.path());
        for (const char* banned : {"ssh_pki_import_privkey", "ssh_userauth_publickey_auto", "ssh_userauth_privatekey_file", "ssh_pki_import_pubkey_file"})
            CHECK_MESSAGE(text.find(banned) == std::string::npos, entry.path().string() << " uses " << banned);
    }
}

TEST_CASE("exec and files") {
    NEED_SSHD;
    Sshd s(open_limits());
    const auto root = s.dir.path().string();
    struct Case {
        const char* name;
        std::string command;
        std::optional<std::uint64_t> timeout;
        std::string out;
        std::optional<std::uint32_t> status;
        rm::ExecOutput::End end;
    };
    const Case cases[] = {
        {"stdout and status", "printf hi; exit 3", {}, "hi", 3, rm::ExecOutput::End::exited},
        {"timeout", "sleep 30", 1, "", std::nullopt, rm::ExecOutput::End::timed_out},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            auto r = s.service->bash("s", "box", c.command, root, c.timeout, {});
            REQUIRE_MESSAGE(r, r.error().msg);
            CHECK((r->out == c.out && r->exit_status == c.status && r->end == c.end));
            CHECK((s.last().action == rm::Action::command && s.last().target.starts_with("cd ")));
        }
    }
    SUBCASE("write, read, edit, list") {
        const auto file = root + "/f.txt";
        auto w = s.service->file("s", "box", file, rm::WriteOp{"one two"}, {});
        REQUIRE_MESSAGE(w, w.error().msg);
        CHECK((w->atomic && w->bytes == 7));
        CHECK(s.service->file("s", "box", file, rm::EditOp{"two", "three"}, {})->bytes == 9);
        CHECK(s.service->file("s", "box", file, rm::ReadOp{}, {})->content == "one three");
        REQUIRE(s.service->file("s", "box", root + "/bin", rm::WriteOp{std::string("\xff\x00", 2)}, {}));
        CHECK(s.service->file("s", "box", root + "/bin", rm::ReadOp{}, {})->encoding == "base64");
        auto listed = s.service->file("s", "box", root, rm::ListOp{}, {});
        REQUIRE(listed);
        CHECK(listed->to_json().find("entries")->as_array()->size() >= 2);
        CHECK(s.last().outcome == rm::Outcome::ok);
    }
    SUBCASE("login shell") {
        auto shell = s.service->open_shell("box", 80, 24);
        REQUIRE_MESSAGE(shell, shell.error().msg);
        REQUIRE((*shell)->write("echo marker$((1+1)); exit 4\n"));
        std::string out;
        while (!(*shell)->closed()) out += (*shell)->read_for(std::chrono::seconds(5)).value_or("");
        CHECK(out.find("marker2") != std::string::npos);
        CHECK((*shell)->exit_status() == 4u);
        CHECK(s.last().session_id == rm::TERMINAL_SESSION);
    }
    SUBCASE("tools") {
        asio::io_context io;
        const auto set = rm::tool_set(s.service);
        std::optional<loa::contracts::ToolResult> result;
        asio::co_spawn(io, set.call({"s"}, std::string(rm::REMOTE_BASH), *loa::runtime::json::parse(R"({"host":"box","command":"echo ok"})")),
                       [&](std::exception_ptr, loa::contracts::ToolResult r) { result = std::move(r); });
        io.run();
        REQUIRE((result && result->has_value()));
    }
}

TEST_CASE("refusals, approvals and host keys") {
    NEED_SSHD;
    struct Case {
        const char* name;
        rm::HostLimits limits;
        std::optional<std::string> known; // none: trusted
        bool authorized;
        std::optional<bool> answer_key;          // a host key prompt is answered
        std::optional<rm::Approval> answer_write; // an approval is answered
        rm::Outcome outcome;
    };
    const Case cases[] = {
        {"read only refuses writes", {.allowed_paths = {"/"}, .read_only = true}, {}, true, {}, {}, rm::Outcome::refused},
        {"outside allowed paths", {.allowed_paths = {"/nowhere"}}, {}, true, {}, {}, rm::Outcome::refused},
        {"approval denied", {.allowed_paths = {"/"}}, {}, true, {}, rm::Approval::deny, rm::Outcome::denied},
        {"approval allowed", {.allowed_paths = {"/"}}, {}, true, {}, rm::Approval::allow_once, rm::Outcome::ok},
        {"new key accepted", open_limits(), "", true, true, {}, rm::Outcome::ok},
        {"new key rejected", open_limits(), "", true, false, {}, rm::Outcome::error},
        {"agent key not authorized", open_limits(), {}, false, {}, {}, rm::Outcome::error},
    };
    for (const auto& c : cases) {
        SUBCASE(c.name) {
            Sshd s(c.limits, c.authorized, c.known);
            std::jthread answerer([&](std::stop_token stop) {
                while (!stop.stop_requested()) {
                    for (const auto& p : s.service->prompts().pending()) {
                        if (std::holds_alternative<rm::HostKeyPrompt>(p.prompt) && c.answer_key) s.service->prompts().answer(p.id, *c.answer_key);
                        if (std::holds_alternative<rm::ApprovalRequest>(p.prompt) && c.answer_write) s.service->prompts().answer(p.id, *c.answer_write);
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(5));
                }
            });
            (void)s.service->file("s", "box", s.dir.path().string() + "/w", rm::WriteOp{"x"}, {});
            CHECK(s.last().outcome == c.outcome);
            if (c.answer_key == true) CHECK(slurp(s.dir.path() / "known_hosts").find(s.host_key.to_openssh()) != std::string::npos);
        }
    }
}
