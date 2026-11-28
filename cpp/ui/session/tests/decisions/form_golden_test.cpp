// Byte-exact checks against `cpp/tests/golden/ui/session/form-*`, written by `cpp/tests/format_golden_gen` with the
// Rust `decisions/form.rs`: each schema parses, takes the generator's edits, and submits the same typed JSON answer.

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "loa/ui/session/decisions/form.hpp"

using namespace loa::ui::session::decisions::form;

namespace {

std::string golden(const std::string& name) {
    std::ifstream in(std::filesystem::path(LOA_GOLDEN_DIR) / "ui" / "session" / name, std::ios::binary);
    REQUIRE(in);
    std::string text{std::istreambuf_iterator<char>(in), {}};
    REQUIRE(text.ends_with('\n'));
    text.pop_back();
    return text;
}

struct Case {
    const char* name;
    std::vector<std::pair<std::size_t, FieldValue>> sets;
    std::vector<std::pair<std::size_t, std::size_t>> toggles;
};

} // namespace

TEST_CASE("form golden: schemas answer with the Rust JSON bytes") {
    const auto text = [](const char* s) { return FieldValue{value::Text{s}}; };
    const std::vector<Case> cases{
        {"typed", {{0, text("dev")}, {1, text("5")}, {2, text("0.5")}}, {{4, 0}}},
        {"defaults", {}, {}},
        {"edited",
         {{0, FieldValue{value::Choice{2}}},
          {1, text(" 9007199254740993 ")},
          {2, text("-0.25")},
          {3, text("1e3")},
          {4, text("")},
          {5, FieldValue{value::Bool{true}}}},
         {}},
    };
    for (const auto& c : cases) {
        INFO(c.name);
        auto form = Form::parse(golden(std::string("form-") + c.name + ".schema.json"));
        REQUIRE(form.has_value());
        for (const auto& [i, v] : c.sets) form->set(i, v);
        for (const auto& [i, option] : c.toggles) form->toggle(i, option);
        CHECK(form->submit() == std::optional<std::string>(golden(std::string("form-") + c.name + ".answer.json")));
    }
}
