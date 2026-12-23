// Address schemes (docs/plugin-system-spec.md §3.4, §19.1, E-36…E-38).
#include "mpvx/cloud_uri.hpp"
#include "mpvx/remote_uri.hpp"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>

using mpvx::RemoteUri;
using mpvx::RemoteUriKind;
using mpvx::SchemeError;
using mpvx::SchemeRule;
using mpvx::SchemeTable;

namespace {

SchemeRule foo_rule() {
    return {"foo", "foo://{space}/v/{id}", "foo://{space}/d/{id}", {"foo://{space}/home"}, "foo:{id}", "foo-plugin"};
}

SchemeError add_error(SchemeRule r) {
    SchemeTable t;
    const auto res = t.add(std::move(r));
    REQUIRE_FALSE(res);
    REQUIRE(t.rules().empty());  // refused: nothing was added
    return res.error();
}

} // namespace

TEST_CASE("SchemeTable reads gdrive:// addresses as parse_cloud_uri does", "[plugin][scheme]") {
    const SchemeTable t = SchemeTable::builtin();
    REQUIRE(t.rules().size() == 1);
    REQUIRE(t.rules()[0].owner == "gdrive");

    // The inputs of "gdrive:// URIs parse and format" in tests/test_config.cpp.
    for (const char* text : {"gdrive://0123/file/1AbC_d-E", "gdrive://0123/root", "gdrive://0123/folder/F1",
                             "gdrive://0123/drive/0AbC", "gdrive://0123/shared-with-me", "gdrive://", "gdrive://0123",
                             "gdrive://0123/", "gdrive://0123/file/", "gdrive://0123/file/a/b", "gdrive://0123/file/a?b",
                             "gdrive://01 23/root", "gdrive://0123/folder/../x", "gdrive://0123/other/x",
                             "http://0123/root", "gdrive://0123/root/"}) {
        INFO(text);
        const auto want = mpvx::parse_cloud_uri(text);
        const auto got = t.parse(text);
        REQUIRE(got.has_value() == want.has_value());
        REQUIRE(t.is_library_root(text) == (want && want->is_library_root()));
        if (!want) {
            REQUIRE_FALSE(t.history_key(text));
            continue;
        }
        REQUIRE(got->scheme == "gdrive");
        REQUIRE(got->space == want->account);
        REQUIRE(got->id == want->id);
        REQUIRE((got->kind == RemoteUriKind::File) == (want->kind == mpvx::CloudUriKind::File));
        REQUIRE((got->kind == RemoteUriKind::Folder) == (want->kind == mpvx::CloudUriKind::Folder));
        const auto key = t.history_key(text);
        REQUIRE(key.has_value() == (want->kind == mpvx::CloudUriKind::File));
        if (key) REQUIRE(*key == mpvx::drive_history_key(want->id));
    }

    // Decided difference: '.' and '~' are allowed here; the Drive plugin refuses them itself.
    REQUIRE(t.parse("gdrive://a/file/x.y~z") == RemoteUri{RemoteUriKind::File, "gdrive", "a", "x.y~z"});
    REQUIRE_FALSE(mpvx::parse_cloud_uri("gdrive://a/file/x.y~z"));
}

TEST_CASE("SchemeTable: IDs", "[plugin][scheme]") {
    REQUIRE(mpvx::is_remote_id("aZ09._~-"));
    REQUIRE(mpvx::is_remote_id("..."));
    REQUIRE(mpvx::is_remote_id(std::string(256, 'a')));
    REQUIRE_FALSE(mpvx::is_remote_id(std::string(257, 'a')));
    for (const char* bad : {"", ".", "..", "a/b", "a b", "a%2f", "\xc3\xa9", "a?b", "a#b"}) {
        INFO(bad);
        REQUIRE_FALSE(mpvx::is_remote_id(bad));
    }
    // E-36
    const SchemeTable t = SchemeTable::builtin();
    REQUIRE(t.parse("gdrive://a/file/" + std::string(256, 'x')));
    for (const std::string& bad : {std::string("gdrive://a/file/.."), std::string("gdrive://a/file/."),
                                   std::string("gdrive://../file/a"), std::string("gdrive://a/file/"),
                                   "gdrive://a/file/" + std::string(257, 'x')}) {
        INFO(bad);
        REQUIRE_FALSE(t.parse(bad));
        REQUIRE(t.known_scheme(bad));
    }
}

TEST_CASE("SchemeTable: rules from manifests", "[plugin][scheme]") {
    SchemeTable t = SchemeTable::builtin();
    REQUIRE(t.add(foo_rule()));
    REQUIRE(t.parse("foo://s/v/1") == RemoteUri{RemoteUriKind::File, "foo", "s", "1"});
    REQUIRE(t.parse("foo://s/d/1") == RemoteUri{RemoteUriKind::Folder, "foo", "s", "1"});
    REQUIRE(t.parse("foo://s/home") == RemoteUri{RemoteUriKind::Root, "foo", "s", ""});
    REQUIRE(t.history_key("foo://s/v/1") == "foo:1");
    REQUIRE_FALSE(t.history_key("foo://s/d/1"));
    REQUIRE(t.parse("gdrive://a/root"));

    REQUIRE(t.known_scheme("foo://"));
    REQUIRE_FALSE(t.known_scheme("foo:1"));
    REQUIRE_FALSE(t.known_scheme("foobar://s/v/1"));
    REQUIRE(t.known_prefix("foo:1"));
    REQUIRE(t.known_prefix("gdrive:abc"));
    REQUIRE_FALSE(t.known_prefix("foo"));
    REQUIRE_FALSE(t.known_prefix("/foo:1"));

    // E-37: a scheme belongs to the plugin that claimed it first; an update may change its rule.
    SchemeRule taken = foo_rule();
    taken.owner = "other";
    REQUIRE(t.add(taken).error() == SchemeError::Taken);
    SchemeRule update = foo_rule();
    update.file = "foo://{space}/video/{id}";
    REQUIRE(t.add(update));
    REQUIRE(t.rules().size() == 2);
    REQUIRE(t.parse("foo://s/video/1"));
    REQUIRE_FALSE(t.parse("foo://s/v/1"));

    // A key may name the space, for services whose IDs are only unique within one.
    SchemeTable spaced;
    SchemeRule r = foo_rule();
    r.history_key = "foo:{space}:{id}";
    REQUIRE(spaced.add(r));
    REQUIRE(spaced.history_key("foo://s/v/1") == "foo:s:1");
}

TEST_CASE("SchemeTable: refused rules", "[plugin][scheme]") {
    auto with_scheme = [](std::string s) {
        return SchemeRule{s, s + "://{space}/v/{id}", s + "://{space}/d/{id}", {}, s + ":{id}", "p"};
    };
    REQUIRE(SchemeTable{}.add(with_scheme("a1")));
    REQUIRE(SchemeTable{}.add(with_scheme("a" + std::string(31, 'b'))));
    for (const char* bad : {"", "a", "1a", "-a", "Foo", "a.b", "a+b", "a_b", "a b"}) {
        INFO(bad);
        REQUIRE(add_error(with_scheme(bad)) == SchemeError::BadScheme);
    }
    REQUIRE(add_error(with_scheme("a" + std::string(32, 'b'))) == SchemeError::BadScheme);
    for (const char* reserved : {"http", "https", "file", "content", "edl", "fd", "lavf", "rtsp", "smb", "ytdl", "mpvx"}) {
        INFO(reserved);
        REQUIRE(add_error(with_scheme(reserved)) == SchemeError::Reserved);
    }

    auto file = [](std::string s) {
        SchemeRule r = foo_rule();
        r.file = std::move(s);
        return r;
    };
    for (const char* bad : {"", "foo://", "foo://{space}", "foo://{space}/v", "foo://v/{id}", "bar://{space}/v/{id}",
                            "foo:{space}/v/{id}", "foo://{space}/v/{id}/", "foo://{space}//{id}", "foo://{space}/v/x{id}",
                            "foo://{space}/{id}/{id}", "foo://{space}/{space}/{id}", "foo://{space}/v/{name}/{id}",
                            "foo://{space}/../{id}", "foo://{space}/a b/{id}", "foo://{space}/a?b/{id}"}) {
        INFO(bad);
        REQUIRE(add_error(file(bad)) == SchemeError::BadTemplate);
    }
    // Two forms that match one address would make its meaning depend on their order.
    REQUIRE(add_error(file("foo://{space}/d/{id}")) == SchemeError::BadTemplate);
    REQUIRE(add_error(file("foo://{space}/{id}")) == SchemeError::BadTemplate);  // also "foo://s/home"

    SchemeRule roots = foo_rule();
    roots.roots.assign(9, "");
    for (std::size_t i = 0; i < roots.roots.size(); ++i) roots.roots[i] = "foo://{space}/r" + std::to_string(i);
    REQUIRE(add_error(roots) == SchemeError::BadTemplate);
    roots.roots.pop_back();
    REQUIRE(SchemeTable{}.add(roots));

    // E-38, and keys that could be mistaken for something else.
    for (const char* bad : {"", "file:{id}", "foo:", "foo:x", "foo{id}", "{id}", "foo://{space}/v/{id}", "foo:{id}{id}",
                            "foo:{id}\t", "foo:{name}:{id}", "bar:{id}", "foo:/{id}"}) {
        INFO(bad);
        SchemeRule r = foo_rule();
        r.history_key = bad;
        REQUIRE(add_error(r) == SchemeError::BadHistoryKey);
    }
}

TEST_CASE("Addresses of unknown plugins are recognized", "[plugin][scheme]") {
    REQUIRE(mpvx::is_unclaimed_remote_uri("foo://s/folder/1"));
    REQUIRE(mpvx::is_unclaimed_remote_uri("foo://s"));
    for (const char* bad : {"http://example.com/x", "https://a/b", "content://a/b", "file:///x", "gdrive://123/root",
                            "gdrive://12 3/root", "foo:", "foo://", "foo://a//b", "foo://a/../b", "foo://a/b/", "foo://a b",
                            "Foo://a/b", "/foo://a", "", "://a"}) {
        INFO(bad);
        REQUIRE_FALSE(mpvx::is_unclaimed_remote_uri(bad));
    }
}

TEST_CASE("History keys of unknown plugins are recognized", "[plugin][scheme]") {
    REQUIRE(mpvx::is_unclaimed_history_key("foo:abc"));
    REQUIRE(mpvx::is_unclaimed_history_key("foo:s1:a.b_c~d-e"));
    for (const char* bad : {"gdrive:abc", "file:abc", "foo:", ":abc", "foo", "", "/foo:abc", "foo:a/b.mkv", "ep1:part one.mkv",
                            "foo://s/v/1", "C:abc", "Foo:abc"}) {
        INFO(bad);
        REQUIRE_FALSE(mpvx::is_unclaimed_history_key(bad));
    }
}

TEST_CASE("The installed scheme table replaces the built-in one", "[plugin][scheme]") {
    const SchemeTable& before = mpvx::scheme_table();
    REQUIRE(before.known_scheme("gdrive://a/root"));
    REQUIRE_FALSE(before.known_scheme("foo://s/home"));

    SchemeTable next = SchemeTable::builtin();
    REQUIRE(next.add(foo_rule()));
    mpvx::install_scheme_table(std::move(next));
    REQUIRE(mpvx::scheme_table().known_scheme("foo://s/home"));
    REQUIRE_FALSE(mpvx::is_unclaimed_remote_uri("foo://s/home"));
    REQUIRE_FALSE(before.known_scheme("foo://s/home"));  // still readable, unchanged

    mpvx::install_scheme_table(SchemeTable::builtin());
    REQUIRE_FALSE(mpvx::scheme_table().known_scheme("foo://s/home"));
}

TEST_CASE("SchemeTable: from a history key back to a file, and addresses from IDs", "[plugin][scheme]") {
    SchemeTable t = SchemeTable::builtin();
    REQUIRE(t.parse_history_key("gdrive:abc") == RemoteUri{RemoteUriKind::File, "gdrive", "", "abc"});
    for (const char* bad : {"gdrive:", "gdrive:a/b", "gdrive", "", "other:abc", "gdrive:a:b", "/home/a.mkv"}) {
        INFO(bad);
        REQUIRE_FALSE(t.parse_history_key(bad));
    }
    REQUIRE(t.file_uri("gdrive", "1", "abc") == "gdrive://1/file/abc");
    REQUIRE(t.folder_uri("gdrive", "1", "abc") == "gdrive://1/folder/abc");
    REQUIRE(t.file_uri("other", "1", "abc").empty());
    REQUIRE(t.owner("gdrive://1/file/abc") == "gdrive");
    REQUIRE(t.owner("gdrive:abc") == "gdrive");
    for (const char* unknown : {"gdrive", "gdriv:abc", "/home/a.mkv", ""}) REQUIRE(t.owner(unknown).empty());

    for (const char* form : {"foo:{space}:{id}", "foo:{id}:{space}", "foo:x-{space}-{id}.y", "foo:{space}-{id}"}) {
        INFO(form);
        REQUIRE(t.add({"foo", "foo://{space}/f/{id}", "foo://{space}/d/{id}", {}, form, "foo"}));
        const auto key = t.history_key("foo://s/f/abc");
        REQUIRE(key);
        REQUIRE(t.parse_history_key(*key) == RemoteUri{RemoteUriKind::File, "foo", "s", "abc"});
    }
    REQUIRE(t.add({"foo", "foo://{space}/f/{id}", "foo://{space}/d/{id}", {}, "foo:{space}{id}", "foo"}));
    REQUIRE_FALSE(t.parse_history_key("foo:sabc"));  // nobody can tell where the ID starts
}
