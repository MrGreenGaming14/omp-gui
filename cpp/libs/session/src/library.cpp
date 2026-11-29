#include "loa/session/library.hpp"

#include <asio.hpp>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>

#include "detail.hpp"
#include "loa/core/schema.hpp"
#include "loa/core/xml.hpp"

namespace loa::session {

namespace fs = std::filesystem;
using core::Draft;
using core::ElementKind;
using core::NodeId;
using core::Value;
namespace attr = core::attr;
using detail::guard;
using detail::take;

namespace {

// Root attribute of an imported child: modification time (unix ms) of the
// native file it was read from.
constexpr std::string_view SOURCE_MODIFIED = "x-loa-source-modified";

// Stable session id for a native child session file (FNV-1a over the path bytes).
std::string child_id(const fs::path& path) {
    std::uint64_t hash = 0xcbf29ce484222325ULL;
    for (const unsigned char byte : path.native()) {
        hash ^= byte;
        hash *= 0x100000001b3ULL;
    }
    char out[32];
    std::snprintf(out, sizeof out, "child-%016llx", static_cast<unsigned long long>(hash));
    return out;
}

// Commits `draft`, raising a failure.
core::Patch commit(core::PatchSink& sink, Draft draft) { return detail::take(sink.commit(std::move(draft))); }

std::int64_t modified_ms(const fs::path& path) {
    std::error_code ec;
    const auto time = fs::last_write_time(path, ec);
    if (ec) return 0;
    const auto sys = std::chrono::file_clock::to_sys(time);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(sys.time_since_epoch()).count();
    return ms < 0 ? 0 : ms;
}

} // namespace

Library::Library(bus::Store store, std::shared_ptr<bus::Bus> bus, bus::NodeKey local,
                 std::shared_ptr<const bus::Authorize> authorize)
    : store_(std::move(store)), bus_(std::move(bus)), local_(local), authorize_(std::move(authorize)) {}

Result<Live> Library::create(std::string_view id) const {
    return guard([&] { return detail::take(attach(id, take(store_.create(id)), core::Dom())); });
}

Result<Live> Library::open(std::string_view id) const {
    if (auto found = live(id)) return std::move(*found);
    return guard([&] {
        auto journal = take(store_.open(id)).first;
        auto dom = take(journal.load());
        return take(attach(id, std::move(journal), std::move(dom)));
    });
}

Result<Live> Library::attach(std::string_view id, bus::Journal journal, core::Dom dom) const {
    auto writer_journal = std::make_shared<bus::JournalWriter>(std::move(journal), sync_);
    bus::WriterConfig config{
        .session = bus::SessionId(id),
        .owner = local_,
        .local = local_,
        .dom = std::move(dom),
        .persist = std::make_unique<bus::JournalPersist>(writer_journal),
        .authorize = authorize_,
    };
    auto writer = bus_->open(std::move(config));
    if (!writer) return std::unexpected(Error::bus(writer.error()));
    {
        std::scoped_lock lock(mutex_);
        journals_.insert_or_assign(std::string(id), writer_journal);
    }
    return Live{std::move(*writer), std::move(writer_journal)};
}

std::optional<Live> Library::live(std::string_view id) const {
    std::shared_ptr<bus::JournalWriter> journal;
    {
        std::scoped_lock lock(mutex_);
        auto it = journals_.find(id);
        if (it == journals_.end()) return std::nullopt;
        journal = it->second;
    }
    auto writer = bus_->get(id);
    if (!writer) return std::nullopt;
    return Live{std::move(writer), std::move(journal)};
}

Result<bool> Library::close(std::string_view id) const {
    std::shared_ptr<bus::JournalWriter> journal;
    {
        std::scoped_lock lock(mutex_);
        if (auto it = journals_.find(id); it != journals_.end()) {
            journal = std::move(it->second);
            journals_.erase(it);
        }
    }
    auto writer = bus_->close(id);
    if (journal)
        if (auto r = journal->close(); !r) return std::unexpected(Error::journal(r.error()));
    return journal != nullptr || writer != nullptr;
}

Result<> Library::remove(std::string_view id) const {
    return guard([&] {
        take(close(id));
        take(store_.remove(id));
    });
}

Result<core::Dom> Library::load(std::string_view id) const {
    if (auto found = live(id)) return found->writer->with_dom([](const core::Dom& dom) { return dom; });
    return guard([&] { return take(take(store_.open(id)).first.load()); });
}

Result<core::Dom> Library::load_at(std::string_view id, std::uint64_t seq) const {
    return guard([&] {
        if (auto found = live(id)) return take(found->journal->load_at(seq));
        return take(take(store_.open(id)).first.load_at(seq));
    });
}

Result<> Library::each_patch(std::string_view id, const std::function<void(const core::Patch&)>& f) const {
    return guard([&] {
        std::optional<bus::Journal> held;
        auto found = live(id);
        if (!found) held.emplace(take(store_.open(id)).first);
        auto patches = take(found ? found->journal->patches(1) : held->patches(1));
        while (auto next = patches.next()) f(take(std::move(*next)));
    });
}

Result<std::vector<std::pair<NodeId, std::uint64_t>>> Library::turn_seqs(std::string_view id) const {
    return guard([&] {
        const auto dom = take(load(id));
        std::vector<std::pair<NodeId, std::uint64_t>> out;
        const auto* root = dom.root();
        if (root == nullptr) return out;
        const NodeId root_id = root->id;
        take(each_patch(id, [&](const core::Patch& patch) {
            const auto* insert = std::get_if<core::op::Insert>(&patch.op);
            if (insert != nullptr && insert->kind == ElementKind::Turn && insert->parent == root_id &&
                dom.contains(patch.node))
                out.emplace_back(patch.node, patch.seq);
        }));
        return out;
    });
}

Result<std::optional<std::uint64_t>> Library::inserted_at(std::string_view id, NodeId node) const {
    std::optional<std::uint64_t> found;
    return each_patch(id, [&](const core::Patch& patch) {
               if (!found && patch.node == node && std::holds_alternative<core::op::Insert>(patch.op)) found = patch.seq;
           }).transform([&] { return found; });
}

Result<core::Dom> Library::before_turn(std::string_view id, NodeId node) const {
    return guard([&] {
        const auto dom = take(load(id));
        const auto is_turn = [&](NodeId n) {
            const auto* found = dom.get(n);
            return found != nullptr && found->kind == ElementKind::Turn;
        };
        std::optional<NodeId> turn;
        if (is_turn(node)) turn = node;
        for (const auto* ancestor : dom.ancestors(node))
            if (!turn && is_turn(ancestor->id)) turn = ancestor->id;
        const auto seq = turn ? take(inserted_at(id, *turn)) : std::nullopt;
        if (!seq) detail::raise(Error::invalid_sequence());
        return take(load_at(id, *seq - 1));
    });
}

Result<core::Dom> Library::through_turn(std::string_view id, NodeId turn) const {
    return guard([&] {
        const auto turns = take(turn_seqs(id));
        auto at = std::ranges::find_if(turns, [&](const auto& t) { return t.first == turn; });
        if (at == turns.end()) detail::raise(Error::invalid_sequence());
        return take(++at != turns.end() ? load_at(id, at->second - 1) : load(id));
    });
}

Result<Live> Library::import(const contracts::Adapter& adapter, const fs::path& native, std::string_view id,
                             std::string_view node) const {
    return import_with(id, node, std::nullopt, [&](const Live& live) -> Result<> {
        return guard([&] { take(adapter.import(native, *live.writer)); });
    });
}

Result<> Library::import_staged(std::string_view id, std::string_view node, std::string_view project,
                                const StagedLoad& load) const {
    const auto io = [](std::string_view what) {
        detail::raise(Error::port("Can't stage the imported session: " + std::string(what)));
    };
    return guard([&] {
        std::string tmpl = (store_.root() / ".import-XXXXXX").string();
        if (::mkdtemp(tmpl.data()) == nullptr) io(std::strerror(errno));
        const fs::path staging(tmpl);
        struct Cleanup {
            fs::path path;
            ~Cleanup() {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        } cleanup{staging};
        Library scratch(take(store_.with_root(staging)), std::make_shared<bus::Bus>(), local_, authorize_);
        scratch.with_sync(sync_);
        const fs::path target = store_.root() / std::string(id);
        const fs::path staged = staging / std::string(id);
        take(scratch.import_with(id, node, project, [&](const Live& live) { return load(staged, target, *live.writer); }));
        take(scratch.close(id));
        std::error_code ec;
        fs::rename(staged, target, ec);
        if (ec) io(ec.message());
    });
}

Result<Live> Library::import_with(std::string_view id, std::string_view node, std::optional<std::string_view> project,
                                  const std::function<Result<>(const Live&)>& load) const {
    auto created = create(id);
    if (!created) return std::unexpected(created.error());
    Live live = std::move(*created);
    auto finished = guard([&] {
        take(load(live));
        struct Root {
            std::optional<NodeId> id;
            std::optional<std::string> native_id, owner;
            bool has_native = false;
        };
        const auto found = live.writer->with_dom([](const core::Dom& dom) {
            Root out;
            if (const auto* root = dom.root()) {
                out.id = root->id;
                if (auto v = root->str_attr(attr::ID)) out.native_id = std::string(*v);
                if (auto v = root->str_attr(attr::NODE)) out.owner = std::string(*v);
                out.has_native = root->attr(attr::NATIVE_ID) != nullptr;
            }
            return out;
        });
        if (!found.id) detail::raise(Error::no_session());
        const NodeId root = *found.id;
        auto& sink = static_cast<core::PatchSink&>(*live.writer);
        if (found.native_id && *found.native_id != id) {
            if (!found.has_native) commit(sink, Draft::set(root, std::string(attr::NATIVE_ID), Value(*found.native_id)));
            commit(sink, Draft::set(root, std::string(attr::ID), Value(id)));
        }
        if (found.owner != node) commit(sink, Draft::set(root, std::string(attr::NODE), Value(node)));
        if (project) commit(sink, Draft::set(root, std::string(attr::PROJECT), Value(*project)));
        take(live.journal->sync());
    });
    if (!finished) {
        // Leave no half imported session behind.
        (void)remove(id);
        return std::unexpected(finished.error());
    }
    return live;
}

Result<std::string> Library::import_child(const contracts::Adapter& adapter, std::string_view parent, NodeId job,
                                          const fs::path& native, std::string_view node) const {
    return guard([&] {
        const auto id = child_id(native);
        const auto modified = modified_ms(native);
        const bool existing = std::ranges::any_of(take(store_.list()), [&](const bus::Listing& l) {
            const auto* info = std::get_if<bus::SessionInfo>(&l);
            return info != nullptr && info->id == id;
        });
        if (existing) {
            const auto dom = take(load(id));
            if (dom.root() != nullptr && dom.root()->int_attr(SOURCE_MODIFIED) == modified) return id;
            take(remove(id));
        }
        const auto forked_at = take(inserted_at(parent, job)).value_or(0);
        auto live = take(import(adapter, native, id, node));
        const auto root = live.writer->with_dom([](const core::Dom& dom) -> std::optional<NodeId> {
            if (const auto* r = dom.root()) return r->id;
            return std::nullopt;
        });
        if (!root) detail::raise(Error::no_session());
        auto& sink = static_cast<core::PatchSink&>(*live.writer);
        commit(sink, Draft::set(*root, std::string(attr::PARENT_SESSION), Value(parent)));
        commit(sink, Draft::set(*root, std::string(attr::FORKED_AT), detail::seq_value(forked_at)));
        commit(sink, Draft::set(*root, std::string(SOURCE_MODIFIED), Value(modified)));
        take(live.journal->sync());
        return id;
    });
}

Result<> Library::export_(const contracts::Adapter& adapter, std::string_view id, const fs::path& out) const {
    return guard([&] { take(adapter.export_(take(load(id)), out)); });
}

Result<> Library::export_xml(std::string_view id, const fs::path& out) const {
    return guard([&] {
        const auto text = core::xml::to_string(take(load(id)));
        std::ofstream file(out, std::ios::binary | std::ios::trunc);
        if (file) file.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!file) detail::raise(Error::port(out.string() + ": " + std::strerror(errno)));
    });
}

Result<std::pair<core::Dom, std::shared_ptr<core::PatchSink>>> Library::fork_now(std::string_view source_id,
                                                                                std::uint64_t seq,
                                                                                std::string_view new_id) const {
    return guard([&] {
        auto found = live(source_id);
        auto forked = take(found ? found->journal->fork(seq, new_id) : take(store_.open(source_id)).first.fork(seq, new_id));
        auto dom = take(forked.load());
        auto attached = take(attach(new_id, std::move(forked), dom));
        return std::pair{std::move(dom), std::shared_ptr<core::PatchSink>(std::move(attached.writer))};
    });
}

Awaitable<Result<std::pair<core::Dom, std::shared_ptr<core::PatchSink>>>> Library::fork(std::string source_id,
                                                                                       std::uint64_t seq,
                                                                                       std::string new_id) const {
    co_return fork_now(source_id, seq, new_id);
}

Awaitable<Result<std::shared_ptr<core::PatchSink>>> Library::fresh(std::string new_id) const {
    auto created = create(new_id);
    if (!created) co_return std::unexpected(created.error());
    co_return std::shared_ptr<core::PatchSink>(std::move(created->writer));
}

} // namespace loa::session
