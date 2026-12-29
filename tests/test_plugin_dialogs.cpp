// The dialogs, pages and jobs of plugins in the window (docs/plugin-system-spec.md §10.4, §10.5).
#include "app/plugin_pages.hpp"
#include "support/plugin_ui.hpp"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <string>
#include <utility>
#include <vector>

using namespace mpvx;
using plugin::ErrorAction;
using plugin::JobView;
using plugin::PluginSettingKind;
using plugin::PluginSettingValue;
using plugin::PluginState;
using plugin::Prompt;
using plugin::RemoteFolder;
using plugin::RemoteFolders;
using test::PluginsHarness;
using test::view;
using Calls = std::vector<std::string>;
using Texts = std::vector<std::string>;

namespace {

const PluginUi& ui_of(PluginsHarness& h) { return h.ui->global<PluginUi>(); }

Prompt prompt(std::uint64_t ticket, Prompt::Kind kind) {
    Prompt p;
    p.ticket = ticket;
    p.kind = kind;
    p.plugin = "a";
    p.plugin_name = "Plugin a";
    p.title = "A title";
    p.text = "Some text.";
    p.submit = "Go";
    return p;
}

plugin::FormField field(PluginSettingKind kind, std::string key, PluginSettingValue fallback) {
    plugin::FormField f;
    f.setting.kind = kind;
    f.setting.label = "The " + key;
    f.setting.key = std::move(key);
    f.setting.fallback = std::move(fallback);
    return f;
}

// What the host says when a question is answered or withdrawn.
void set_dialogs(PluginsHarness& h, std::vector<Prompt> prompts) {
    h.host->dialogs = std::move(prompts);
    h.host->on_changed();
    h.pump();
}

Texts names(const std::shared_ptr<slint::Model<PluginFolder>>& rows) {
    Texts out;
    for (std::size_t i = 0; i < rows->row_count(); ++i) out.emplace_back(rows->row_data(i)->name);
    return out;
}
Texts trail(PluginsHarness& h) {
    Texts out;
    const auto rows = ui_of(h).get_trail();
    for (std::size_t i = 0; i < rows->row_count(); ++i) out.emplace_back(*rows->row_data(i));
    return out;
}

plugin::Error failure(plugin::ErrorCode code, std::string text) {
    plugin::Error e;
    e.code = code;
    e.user_message = std::move(text);
    return e;
}

} // namespace

TEST_CASE("Dialogs of plugins: a question names the plugin, and one is shown at a time", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    REQUIRE(ui_of(h).get_dialog().kind == PluginDialogKind::None);
    Prompt second = prompt(6, Prompt::Kind::Confirm);
    second.plugin = "other";
    second.plugin_name = std::string(64, 'W');
    second.title = "Another title";
    second.danger = true;
    set_dialogs(h, {prompt(5, Prompt::Kind::Confirm), second});
    REQUIRE(ui_of(h).get_dialog().kind == PluginDialogKind::Confirm);
    REQUIRE(h.shows("A title"));
    REQUIRE(h.shows("Some text."));
    REQUIRE(h.shows("Plugin a"));
    REQUIRE_FALSE(h.shows("Another title"));

    h.press_last("Go");
    REQUIRE(h.host->calls == Calls{"accept 5"});
    set_dialogs(h, {second});
    REQUIRE(h.shows("Another title"));
    REQUIRE(h.shows(second.plugin_name));
    // However long the name is that it has chosen, its ID can be read.
    const auto id = h.find("(other)");
    const auto button = h.find("Cancel");
    REQUIRE(id.size() == 1);
    REQUIRE(id[0].size().width > 20);
    REQUIRE(id[0].absolute_position().x + id[0].size().width <= button[button.size() - 1].absolute_position().x + 200);
    h.press_last("Cancel");
    REQUIRE(h.host->calls.back() == "close 6");
    set_dialogs(h, {});
    REQUIRE(ui_of(h).get_dialog().kind == PluginDialogKind::None);
    REQUIRE_FALSE(h.shows("Another title"));
    ui_of(h).invoke_submit_dialog();  // a late click
    ui_of(h).invoke_cancel_dialog();
    REQUIRE(h.host->calls.size() == 2);
}

TEST_CASE("Dialogs of plugins: signing in can only be cancelled", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    Prompt p = prompt(1, Prompt::Kind::SignIn);
    p.link = "https://accounts.example.com/auth?" + std::string(600, 'x');
    set_dialogs(h, {p});
    REQUIRE(h.shows("Some text."));
    REQUIRE_FALSE(h.shows("Go"));
    ui_of(h).invoke_submit_dialog();
    REQUIRE(h.host->calls.empty());
    // The browser may not have opened. However long the link is, the dialog stays as wide as it was.
    REQUIRE(ui_of(h).get_dialog().link == slint::SharedString(p.link));
    REQUIRE(h.find("Link of the sign-in page").size() == 1);
    REQUIRE(h.find("Link of the sign-in page")[0].size().width < 400);
    h.press_last("Copy link");
    REQUIRE(h.shows("Copied"));
    REQUIRE(h.host->calls.empty());  // the dialog stays
    h.press_last("Cancel");
    REQUIRE(h.host->calls == Calls{"close 1"});
    set_dialogs(h, {prompt(2, Prompt::Kind::Confirm)});
    REQUIRE_FALSE(h.shows("Copy link"));
}

TEST_CASE("Dialogs of plugins: a form sends what is in its fields", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    Prompt p = prompt(3, Prompt::Kind::Form);
    p.fields = {field(PluginSettingKind::Toggle, "toggle", false), field(PluginSettingKind::Number, "number", 1.0),
                field(PluginSettingKind::Choice, "choice", std::string("one")), field(PluginSettingKind::Text, "text", std::string("old")),
                field(PluginSettingKind::Text, "untouched", std::string("same"))};
    p.fields[1].setting.min = 0;
    p.fields[1].setting.max = 2;
    p.fields[1].setting.step = 0.1;
    p.fields[2].setting.options = {{"one", "The first"}, {"two", "The second"}};
    plugin::FormField list;
    list.checklist = true;
    list.setting.key = "list";
    list.setting.label = "The list";
    list.setting.group = "Videos";
    list.setting.options = {{"x", "Video x"}, {"y", "Video y"}, {"z", "Video z"}};
    list.checked = {"y"};
    p.fields.push_back(list);
    set_dialogs(h, {p});

    const PluginUi& g = ui_of(h);
    REQUIRE(g.get_fields()->row_count() == 6);
    REQUIRE(h.shows("Videos"));
    REQUIRE(h.shows("1 of 3 selected"));
    g.invoke_field_bool(0, true);
    g.invoke_field_number(1, 0.3F);
    g.invoke_field_choice(2, 1);
    g.invoke_field_text(3, "new");
    REQUIRE(g.get_fields()->row_data(0)->row.bool_value);
    REQUIRE(g.get_fields()->row_data(1)->row.value_text == "0.3");
    REQUIRE(g.get_fields()->row_data(2)->row.choice_index == 1);
    REQUIRE_FALSE(g.get_fields()->row_data(2)->row.modified);
    g.invoke_field_check(5, 0, true);
    g.invoke_field_check(5, 1, false);
    REQUIRE(g.get_fields()->row_data(5)->checked == 1);
    // Nothing of this exists.
    g.invoke_field_check(0, 0, true);
    g.invoke_field_check(9, 0, true);
    g.invoke_field_bool(5, true);
    g.invoke_field_choice(2, 7);
    h.press_last("Go");
    REQUIRE(h.host->calls == Calls{"accept 3"});
    const plugin::PromptAnswer& a = h.host->prompt_answers.at(0);
    REQUIRE(a.values.size() == 5);
    REQUIRE(a.values.at("toggle") == PluginSettingValue(true));
    REQUIRE(std::get<double>(a.values.at("number")) == Catch::Approx(0.3).epsilon(1e-12));
    REQUIRE(a.values.at("choice") == PluginSettingValue(std::string("two")));
    REQUIRE(a.values.at("text") == PluginSettingValue(std::string("new")));
    REQUIRE(a.values.at("untouched") == PluginSettingValue(std::string("same")));
    REQUIRE(a.checked.at("list") == Texts{"x"});

    // Refused: what was entered stays.
    p.problem = "The text is wrong.";
    set_dialogs(h, {p});
    REQUIRE(h.shows("The text is wrong."));
    REQUIRE(g.get_fields()->row_data(0)->row.bool_value);
    h.press("Select all");
    REQUIRE(h.shows("3 of 3 selected"));
    h.press_last("Go");
    REQUIRE(h.host->prompt_answers.at(1).checked.at("list") == Texts{"x", "y", "z"});
    h.press("Select none");
    h.press_last("Go");
    REQUIRE(h.host->prompt_answers.at(2).checked.at("list").empty());
}

TEST_CASE("Dialogs of plugins: a file comes from the system's dialog", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    Prompt p = prompt(4, Prompt::Kind::PickFile);
    p.extensions = {"json", "txt"};
    set_dialogs(h, {p});
    REQUIRE(h.file_dialogs.size() == 1);
    REQUIRE(h.file_dialogs[0].title == "Plugin a (a): A title");
    REQUIRE(h.file_dialogs[0].filters.at(0).globs == Texts{"*.json", "*.txt"});
    REQUIRE(ui_of(h).get_dialog().kind == PluginDialogKind::None);  // one dialog is enough
    h.file_answers.at(0)({.status = DialogStatus::Selected, .path = "/files/big.json"});
    REQUIRE(h.host->calls == Calls{"accept 4"});
    REQUIRE(h.host->prompt_answers.at(0).file == "/files/big.json");

    p.problem = "This file is larger than 1 MiB.";
    set_dialogs(h, {p});
    REQUIRE(h.file_dialogs.size() == 1);
    REQUIRE(h.shows("This file is larger than 1 MiB."));
    h.press("Choose another file…");
    h.press("Choose another file…");  // it is open already
    REQUIRE(h.file_dialogs.size() == 2);
    h.file_answers.at(1)({.status = DialogStatus::Cancelled, .path = {}});
    REQUIRE(h.host->calls == Calls{"accept 4", "close 4"});
}

TEST_CASE("Dialogs of plugins: no file picker, and an answer that comes too late", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    set_dialogs(h, {prompt(1, Prompt::Kind::PickFile)});
    REQUIRE(h.file_dialogs.at(0).filters.empty());
    h.file_answers.at(0)({.status = DialogStatus::Unavailable, .path = {}});
    REQUIRE(h.shows("No file picker is available."));
    set_dialogs(h, {prompt(1, Prompt::Kind::PickFile)});  // something else has changed
    REQUIRE(h.shows("No file picker is available."));
    REQUIRE(h.host->calls.empty());  // the user can still close it
    set_dialogs(h, {prompt(2, Prompt::Kind::PickFile)});
    REQUIRE(h.file_dialogs.size() == 2);
    // The plugin has stopped, and another one asks while the first dialog is still open.
    set_dialogs(h, {prompt(3, Prompt::Kind::PickFile)});
    REQUIRE(h.file_dialogs.size() == 2);
    h.file_answers.at(1)({.status = DialogStatus::Selected, .path = "/files/for-2"});
    REQUIRE(h.host->calls.empty());
    REQUIRE(h.file_dialogs.size() == 3);
    h.file_answers.at(2)({.status = DialogStatus::Selected, .path = "/files/for-3"});
    REQUIRE(h.host->calls == Calls{"accept 3"});

    // mpvx itself has a file dialog open.
    set_dialogs(h, {prompt(4, Prompt::Kind::PickFile)});
    h.file_answers.at(3)({.status = DialogStatus::Busy, .path = {}});
    REQUIRE(h.shows("Close the other file dialog first."));
    h.press("Choose another file…");
    REQUIRE(h.file_dialogs.size() == 5);
}

TEST_CASE("Dialogs of plugins: however long the text is, the buttons stay in the window", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    h.ui->window().set_size(slint::LogicalSize({640.f, 400.f}));
    const auto inside = [&](std::string_view label) {
        int found = 0;
        for (const auto& e : h.find(label)) {
            if (e.accessible_role() != slint::language::AccessibleRole::Button) continue;
            const auto at = e.absolute_position();
            const auto size = e.size();
            INFO(label << ": " << at.x << ", " << at.y << ", " << size.width << " x " << size.height);
            CHECK((at.x >= 0 && at.y >= 0 && at.x + size.width <= 640 && at.y + size.height <= 400));
            ++found;
        }
        return found > 0;
    };
    std::string many;
    for (int i = 0; i < 100; ++i) many += "A line of the text.\n";
    Prompt p = prompt(1, Prompt::Kind::Confirm);
    p.text = many;
    set_dialogs(h, {p});
    REQUIRE(inside("Go"));
    REQUIRE(inside("Cancel"));
    set_dialogs(h, {});

    plugin::Consent c;
    c.id = "b";
    c.name = "Plugin b";
    c.version = "1.0.0";
    for (int i = 0; i < 14; ++i) c.permissions.push_back({"Do something that takes " + std::to_string(i) + " words or more to say, which is why it has two lines", false, false});
    h.ui->global<PluginUi>().invoke_install_from("owner/b");
    h.host->questions.at(0)(c);
    h.pump();
    REQUIRE(inside("Install"));
    h.press_last("Cancel");
    h.pump();

    // Whose message it is, and the button that helps.
    h.ui->set_toast_text(slint::SharedString("Plugin a: " + std::string(290, 'x')));
    h.ui->set_toast_action("Play anyway");
    h.pump();
    REQUIRE(inside("Play anyway"));
    many.clear();
    for (int i = 0; i < 60; ++i) many += "word ";
    h.ui->set_toast_text(slint::SharedString("Plugin a: " + many));
    REQUIRE(inside("Play anyway"));
}

TEST_CASE("Folder browser: places, folders, more of them, and choosing one", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    Prompt p = prompt(8, Prompt::Kind::PickFolder);
    p.space = "s2";
    p.purpose = "save";
    set_dialogs(h, {p});
    const PluginUi& g = ui_of(h);
    REQUIRE(h.host->calls == Calls{"browse / "});
    REQUIRE(g.get_folders_loading());
    REQUIRE_FALSE(g.get_can_select());

    h.host->folder_questions.at(0)(RemoteFolders{{{"s1", "root", "First", "me", false}, {"s2", "root", "Second", "", false}}, "", false});
    REQUIRE(g.get_places()->row_count() == 0);  // the answer comes on another thread
    h.pump();
    REQUIRE(names(g.get_places()) == Texts{"First", "Second"});
    REQUIRE(g.get_place() == 1);  // where the plugin wants to begin
    REQUIRE(h.host->calls.back() == "browse s2/root ");
    h.host->folder_questions.at(1)(RemoteFolders{{{"s2", "f1", "Films", "", true}}, "next", true});
    h.pump();
    REQUIRE(names(g.get_folders()) == Texts{"Films"});
    REQUIRE(trail(h) == Texts{"Second"});
    REQUIRE_FALSE(g.get_can_select());
    REQUIRE(g.get_can_create());
    REQUIRE(g.get_more_folders());

    g.invoke_load_more();
    g.invoke_load_more();  // only once
    REQUIRE(h.host->calls.back() == "browse s2/root next");
    REQUIRE(h.host->folder_questions.size() == 3);
    REQUIRE(names(g.get_folders()) == Texts{"Films"});  // they stay
    h.host->folder_questions.at(2)(RemoteFolders{{{"s2", "f2", "Series", "", true}}, "", true});
    h.pump();
    REQUIRE(names(g.get_folders()) == Texts{"Films", "Series"});
    REQUIRE_FALSE(g.get_more_folders());

    g.invoke_open_folder(1);
    REQUIRE(h.host->calls.back() == "browse s2/f2 ");
    REQUIRE(g.get_can_select());  // while it loads
    g.invoke_folder_up();         // before the answer
    REQUIRE(h.host->calls.back() == "browse s2/root ");
    h.host->folder_questions.at(3)(RemoteFolders{{{"s2", "late", "Too late", "", true}}, "", true});
    h.pump();
    REQUIRE(names(g.get_folders()).empty());
    h.host->folder_questions.at(4)(RemoteFolders{{{"s2", "f1", "Films", "", true}}, "", true});
    h.pump();
    REQUIRE(names(g.get_folders()) == Texts{"Films"});
    g.invoke_folder_up();  // it is the top already
    REQUIRE(h.host->folder_questions.size() == 5);

    g.invoke_create_folder("New one");
    REQUIRE(h.host->calls.back() == "create s2/root/New one");
    h.host->created.at(0)(RemoteFolder{"s2", "f9", "New one", "", true});
    h.pump();
    REQUIRE(trail(h) == Texts{"Second", "New one"});
    REQUIRE(h.host->calls.back() == "browse s2/f9 ");
    h.press("Select \"New one\"");
    REQUIRE(h.host->calls.back() == "accept 8");
    REQUIRE(h.host->prompt_answers.at(0).space == "s2");
    REQUIRE(h.host->prompt_answers.at(0).folder == "f9");
    REQUIRE(h.host->prompt_answers.at(0).name == "New one");
}

TEST_CASE("Folder browser: errors, and nothing to choose", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    const PluginUi& g = ui_of(h);
    set_dialogs(h, {prompt(1, Prompt::Kind::PickFolder)});
    h.host->folder_questions.at(0)(std::unexpected(failure(plugin::ErrorCode::Unavailable, "Plugin a can't show its folders now.")));
    h.pump();
    REQUIRE(h.shows("Plugin a can't show its folders now."));
    REQUIRE_FALSE(g.get_folders_loading());
    ui_of(h).invoke_submit_dialog();
    REQUIRE(h.host->calls == Calls{"browse / "});

    set_dialogs(h, {});
    set_dialogs(h, {prompt(2, Prompt::Kind::PickFolder)});
    h.host->folder_questions.at(1)(RemoteFolders{});
    h.pump();
    REQUIRE(h.shows("There are no folders to choose from."));

    set_dialogs(h, {prompt(3, Prompt::Kind::PickFolder)});
    h.host->folder_questions.at(2)(RemoteFolders{{{"s", "r", "Only", "", true}}, "", false});
    h.pump();
    h.host->folder_questions.at(3)(RemoteFolders{});
    h.pump();
    REQUIRE(h.shows("No folders here."));
    REQUIRE_FALSE(h.shows("New folder"));
    REQUIRE(g.get_can_select());
    g.invoke_create_folder("x");
    h.host->created.at(0)(std::unexpected(failure(plugin::ErrorCode::Internal, "The folder wasn't created.")));
    h.pump();
    REQUIRE(h.shows("The folder wasn't created."));
    REQUIRE(trail(h) == Texts{"Only"});
}

TEST_CASE("A plugin's own page: rows, steps, buttons and the entry in the rail", "[ui][plugin][dialogs]") {
    auto v = view("a", PluginState::Ready);
    v.own_page = true;
    v.secrets_in_file = true;
    v.page = {{"Accounts", false, {{"account", "me@example.com", "15 GB", "Connected", 0.5, {{"Remove", "remove", R"({"id":1})", true}, {"Rename", "rename", "", false}}}}},
              {"Set up", true, {{"", "Create a project", "", "", std::nullopt, {}}, {"", "Import the file", "", "", std::nullopt, {{"Import…", "import", "", false}}}}}};
    PluginsHarness h({v, view("b", PluginState::Ready)});
    const PluginUi& g = ui_of(h);
    REQUIRE(g.get_rail()->row_count() == 1);
    REQUIRE(g.get_rail_active() == -1);
    REQUIRE(g.get_page()->row_count() == 0);
    h.press("Plugin a", slint::language::AccessibleRole::Tab);
    REQUIRE(g.get_rail_active() == 0);
    REQUIRE(h.host->calls.back() == "page a");
    REQUIRE(g.get_page()->row_count() == 3);
    REQUIRE(h.shows("Accounts"));
    REQUIRE(h.shows("me@example.com"));
    REQUIRE(h.shows("Connected"));
    REQUIRE(h.shows("This system has no keyring, so Plugin a keeps its passwords in a file that only you can read."));
    REQUIRE(g.get_page()->row_data(0)->progress == Catch::Approx(0.5F));
    REQUIRE(g.get_page()->row_data(1)->step == 1);
    REQUIRE(g.get_page()->row_data(1)->first);
    REQUIRE(g.get_page()->row_data(2)->step == 2);
    REQUIRE_FALSE(g.get_page()->row_data(2)->first);
    REQUIRE(g.get_page()->row_data(2)->progress < 0);

    // The new row has the same buttons, so a click that has begun isn't lost.
    const auto buttons = g.get_page()->row_data(0)->buttons;
    h.host->views[0].page[0].rows[0].progress = 0.6;
    h.ctrl->refresh();
    REQUIRE(g.get_page()->row_data(0)->buttons == buttons);
    REQUIRE(g.get_page()->row_data(0)->progress == Catch::Approx(0.6F));

    h.press("Import…");
    REQUIRE(h.host->calls.back() == "run a import page ");
    g.invoke_page_button(0, 0);
    REQUIRE(h.host->calls.back() == "run a remove page ");
    REQUIRE(h.host->contexts.back().args == R"({"id":1})");
    const auto n = h.host->calls.size();
    g.invoke_page_button(0, 2);
    g.invoke_page_button(3, 0);
    g.invoke_page_button(-1, 0);
    REQUIRE(h.host->calls.size() == n);

    h.press("Plugins", slint::language::AccessibleRole::Tab);
    REQUIRE(g.get_rail_active() == -1);
    REQUIRE(g.get_page()->row_count() == 0);
    h.host->views[0].enabled = false;
    h.ctrl->refresh();
    REQUIRE(g.get_rail()->row_count() == 0);
}

TEST_CASE("Jobs of plugins: the words for how far they are", "[plugin][dialogs]") {
    JobView j;
    REQUIRE(app::job_status(j) == "Waiting");
    j.state = JobView::State::Running;
    REQUIRE(app::job_status(j) == "Running");
    REQUIRE(app::job_progress(j) == Catch::Approx(0.0));
    j.unit = "MB";
    j.phases = {{"Prepare", 100, 100}, {"Upload", 412, 1200}};
    j.eta_s = 43.7;
    REQUIRE(app::job_status(j) == "Upload · 412 of 1200 MB · 43 s left");
    REQUIRE(app::job_progress(j) == Catch::Approx((1 + 412.0 / 1200) / 2));
    j.eta_s = 61;
    REQUIRE(app::job_status(j) == "Upload · 412 of 1200 MB · 2 min left");
    j.eta_s = 5400;
    REQUIRE(app::job_status(j) == "Upload · 412 of 1200 MB · 1 h 30 min left");
    j.state = JobView::State::Paused;
    REQUIRE(app::job_status(j) == "Paused · Upload · 412 of 1200 MB");
    j.state = JobView::State::Running;
    j.eta_s.reset();
    j.phases = {{"Prepare", 1.25, 0}};  // nobody knows how much it is
    j.message = "Slow server";
    REQUIRE(app::job_status(j) == "Prepare · 1.2 MB · Slow server");
    j.state = JobView::State::Failed;
    REQUIRE(app::job_status(j) == "Slow server");
    j.message.clear();
    REQUIRE(app::job_status(j) == "Failed");
    j.state = JobView::State::Done;
    REQUIRE(app::job_status(j) == "Done");
}

TEST_CASE("Jobs of plugins: the popover and its buttons", "[ui][plugin][dialogs]") {
    PluginsHarness h({view("a", PluginState::Ready)});
    const PluginUi& g = ui_of(h);
    JobView j;
    j.plugin = "a";
    j.plugin_name = "Plugin a";
    j.id = "t1";
    j.title = "Movie.mkv";
    j.detail = "Videos";
    j.state = JobView::State::Running;
    j.phases = {{"Upload", 1, 4}};
    j.actions = {{"Pause", "pause", R"({"id":"t1"})", false}, {"Cancel it", "cancel", "", true}};
    JobView failed = j;
    failed.id = "t2";
    failed.title = "Other.mkv";
    failed.state = JobView::State::Failed;
    failed.message = "The disk is full.";
    failed.actions.clear();
    h.host->running = {j, failed};
    h.ctrl->refresh();
    REQUIRE(g.get_jobs()->row_count() == 2);
    REQUIRE(g.get_jobs_active() == 1);
    REQUIRE(g.get_jobs_progress() == Catch::Approx(0.25F));
    REQUIRE_FALSE(h.shows("Movie.mkv"));
    g.set_jobs_open(true);
    REQUIRE(h.shows("Movie.mkv"));
    REQUIRE(h.shows("Plugin a · Videos"));
    REQUIRE(h.shows("The disk is full."));
    const auto buttons = g.get_jobs()->row_data(0)->buttons;
    h.host->running[0].phases[0].done = 2;
    h.ctrl->refresh();
    REQUIRE(g.get_jobs()->row_data(0)->buttons == buttons);
    h.press("Pause");
    REQUIRE(h.host->calls == Calls{"run a pause job "});
    REQUIRE(h.host->contexts.at(0).job == "t1");
    REQUIRE(h.host->contexts.at(0).args == R"({"id":"t1"})");
    h.press("Cancel it");  // asks first
    REQUIRE(h.host->calls.size() == 1);
    h.press_last("Cancel it");
    REQUIRE(h.host->calls.back() == "run a cancel job ");
    h.host->running.clear();
    h.ctrl->refresh();
    REQUIRE_FALSE(g.get_jobs_open());
}
