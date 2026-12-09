// ---------------------------------------------------------------------------
//  steammock_gui - the live view.
// ---------------------------------------------------------------------------
//  The backend with a window on it: which games are attached, what they are
//  asking, what they were told, and - next - what they should be told instead.
//
//  It drives the same Server the console does, and only ever reads snapshots.
//  The server answers calls on its own threads; this thread draws copies of
//  what it has seen, so nothing here can stall a game and nothing here decides
//  an answer.
//
//  The panels are child regions of one full-window host, so the layout is
//  ImGui's problem rather than arithmetic: the last panel in each column takes
//  whatever is left, which means no panel can be clipped by the window size or
//  by the display's scaling.
//
//  The calls have two views, because one game in its own loop is enough to make
//  the other one useless: a frame that polls a call that nobody answers buries
//  everything else, and the first thing anyone wants is the shape rather than
//  the sequence. "by function" counts what the game asks for, most-called first;
//  "live" is the call-by-call list it scrolls past.
//
//  Build it with -DSTEAMMOCK_BUILD_GUI=ON (see README, "The live view").
// ---------------------------------------------------------------------------

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "bridge/defaults.hpp"
#include "bridge/log.hpp"
#include "bridge/scenario.hpp"
#include "bridge/server.hpp"
#include "bridge/surface.hpp"
#include "overlay_window.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <GLFW/glfw3.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

namespace
{

using steammock::Achievement;
using steammock::CallRecord;
using steammock::FriendSnapshot;
using steammock::Json;
using steammock::LogLevel;
using steammock::Overrides;
using steammock::Server;
using steammock::ServerOptions;
using steammock::SessionSnapshot;
using steammock::SurfaceCall;
using steammock::SurfaceParam;

// Enough log to see what happened, not enough to grow without bound while a
// game runs for hours.
constexpr std::size_t kMaxLogLines = 2000;

// The calls list, bounded the same way and for the same reason: the run's own record is
// the transcript, and this is a window on the newest of it. Generous, because scrolling
// back through what a game asked is the point of the list.
constexpr std::size_t kMaxCallRows = 20000;

// Shift+Tab, seen while the game rather than this window has focus - which is where
// Steam's overlay sees it. The callback only sets a flag; the frame loop is what opens
// or closes the overlay, so nothing here runs in the middle of a message the window is
// handling.
std::atomic<bool> g_overlay_hotkey{false};

#if defined(_WIN32)
LRESULT CALLBACK overlay_hotkey_proc(int code, WPARAM wparam, LPARAM lparam)
{
    if (code == HC_ACTION && (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN))
    {
        // The message delivers the pointer as LPARAM, so this is the API's cast rather
        // than a shortcut around a type - which is what the check cannot see.
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>( // NOLINT(performance-no-int-to-ptr)
            lparam);
        if (key->vkCode == VK_TAB && (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0)
        {
            g_overlay_hotkey.store(true);
            // Steam consumes Shift+Tab while its overlay is up, so the game does not
            // also see it as input; a hook that let it through would be a hotkey the
            // game acted on as well.
            return 1;
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
#endif

// The port field, read the way the console front end reads its own option. Empty
// or unreadable means "let the operating system pick one", which is what the hint
// beside the field says.
std::uint16_t port_of(const char* text)
{
    unsigned value = 0;
    return steammock::parse_number(text, 65535u, value) ? static_cast<std::uint16_t>(value)
                                                        : static_cast<std::uint16_t>(0);
}

// `out` is only worth showing when the call had any.
std::string out_suffix(const CallRecord& record)
{
    if (!record.out.is_object() || record.out.empty())
    {
        return std::string();
    }
    return "\nout " + record.out.dump();
}

// A panel's title, drawn inside the child region that holds it.
void panel_header(const char* title)
{
    ImGui::TextDisabled("%s", title);
    ImGui::Separator();
}

// The entry a call starts from when nobody has an opinion yet: the value that says "nothing
// happened", so an override begins at the dullest answer and the change is the part somebody
// meant. The kinds are the ones `gen/steam_api_surface.json` carries.
std::string default_entry_for(const char* returns)
{
    const char* kind = returns == nullptr ? "" : returns;
    Json entry = Json::object();
    if (std::strcmp(kind, "void") == 0)
    {
        return entry.dump(); // nothing comes back, so the entry says nothing
    }
    if (std::strcmp(kind, "bool") == 0)
    {
        entry["ret"] = false;
    }
    else if (std::strcmp(kind, "float") == 0 || std::strcmp(kind, "double") == 0)
    {
        entry["ret"] = 0.0;
    }
    else if (std::strcmp(kind, "cstring") == 0)
    {
        entry["ret"] = "";
    }
    else
    {
        entry["ret"] = 0;
    }
    return entry.dump();
}

// How often one call has been seen, and how much of it was answered. Kept as the
// calls arrive rather than counted from the history, because the history grows
// without bound while a game runs - and the panel that shows this is the one
// that has to stay usable when a game has made tens of thousands of calls.
// One record's answer in the words a `scripted` entry uses, which is what a scenario file, a
// transcript and the config tab all read.
std::string entry_of(const CallRecord& record)
{
    Json entry = Json::object();
    if (!record.ret.is_null())
    {
        entry["ret"] = record.ret;
    }
    // An out-parameter is the harder half of an entry to write by hand, and the half a call
    // cannot be answered without, so it comes along when there was one.
    if (record.out.is_object() && !record.out.empty())
    {
        entry["out"] = record.out;
    }
    return entry.dump();
}

// One row of the `config` tab's list: either a call to draw, or the header that opens the group of
// an interface's methods. A header carries no call, which is what tells the two apart.
struct ConfigRow
{
    const SurfaceCall* call = nullptr;
    const char* group = nullptr;
};

// `(cstring pchName, float* pData) -> bool`, which is what turns a row from a name into a call.
//
// The surface carries a slot's parameters already, because the stub marshals them, so this is
// only a rendering of what the build knows. Types are what tell two overloads apart - `GetStat`
// takes an `int32*` where `GetStat0` takes a `float*` - and the parameter names are the keys an
// override's `out` object uses, so both are here. The filter matches this text as well, which is
// why the name is not part of it: a row draws the name in one column and this in the next.
std::string call_signature(const SurfaceCall& call)
{
    std::string signature = "(";
    for (std::size_t index = 0; index < call.param_count; ++index)
    {
        const SurfaceParam& param = call.params[index];
        if (index != 0u)
        {
            signature += ", ";
        }
        signature += param.type != nullptr ? param.type : "?";
        if (param.out)
        {
            signature.push_back('*');
        }
        if (param.name != nullptr && param.name[0] != '\0')
        {
            signature.push_back(' ');
            signature += param.name;
        }
    }
    signature += ") -> ";
    signature += call.returns != nullptr ? call.returns : "?";
    return signature;
}

struct CallTally
{
    std::size_t calls = 0;
    std::size_t answered = 0;
    double total_ms = 0.0;
    // The last answer this call gave, in the words a `scripted` entry uses. Kept as the calls
    // arrive rather than looked for in the history, because the config tab asks it of every
    // exported call it draws - and walking a twenty-thousand record history per row per frame
    // is not a thing a window can do.
    std::string entry;
};

using CallTallies = std::map<std::string, CallTally>;

// ---------------------------------------------------------------------------
//  The window's state: the server, what it has told us so far, and what the
//  person at the keyboard has typed.
// ---------------------------------------------------------------------------
class LiveView
{
  public:
    // The two fields a person would type are seeded from the one place the default
    // address lives, so the window and the console cannot disagree about where a
    // game is expected to connect.
    LiveView()
    {
        std::snprintf(_host, sizeof(_host), "%s", steammock::kDefaultHost);
        std::snprintf(_port, sizeof(_port), "%u", static_cast<unsigned>(steammock::kDefaultPort));
    }

    ~LiveView() { stop(); }

    LiveView(const LiveView&) = delete;
    LiveView& operator=(const LiveView&) = delete;

    void set_scenario(const char* scenario)
    {
        std::snprintf(_scenario, sizeof(_scenario), "%s", scenario);
    }

    void set_host(const char* host) { std::snprintf(_host, sizeof(_host), "%s", host); }

    void set_port(const char* port) { std::snprintf(_port, sizeof(_port), "%s", port); }

    void set_start(bool start) { _start_on_launch = start; }

    void set_transcript(const char* transcript)
    {
        std::snprintf(_transcript, sizeof(_transcript), "%s", transcript);
    }

    void set_state(const char* state) { std::snprintf(_state, sizeof(_state), "%s", state); }

    // The overlay itself is not drawn here: each game gets a topmost window of its
    // own, placed over that game's frame, so two clients never share one page.
    // Shift+Tab is routed to the game whose window has focus, which is the one
    // Steam would act on - not the row this window happens to have selected.
    bool toggle_overlay() { return _server && _overlays.toggle_foreground(*_server, _games); }

    void sync_overlays()
    {
        if (_server)
        {
            _overlays.sync(_games);
        }
    }

    void render_overlays()
    {
        if (_server)
        {
            _overlays.render(*_server, _games);
        }
    }

    void shutdown_overlays() { _overlays.clear(); }

    void draw()
    {
        if (_start_on_launch)
        {
            // --start, so the window comes up serving without a click - which is
            // also what makes it usable from a script.
            _start_on_launch = false;
            start();
        }
        pull();

        draw_layout();
    }

  private:
    // -- layout ------------------------------------------------------------

    // One host window, with every panel placed into it from a size that is known
    // before anything is drawn. Each column's heights add up to the window, and
    // so do the two column widths, so no panel can be clipped by the window
    // being smaller than the arithmetic assumed - which is what children sized
    // with "take the rest" cannot promise, because they measure as they go.
    void draw_layout()
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        constexpr float margin = 8.0f;
        constexpr float gap = 8.0f;

        const float inner_w = std::max(display.x - margin * 2.0f, 640.0f);
        const float column_h = std::max(display.y - margin * 2.0f, 380.0f);

        const float left_w = std::max(inner_w * 0.42f, 300.0f);
        const float right_w = std::max(inner_w - left_w - gap, 300.0f);

        const float controls_h = 168.0f;
        const float games_h = std::max((column_h - controls_h - gap * 2.0f) * 0.5f, 90.0f);
        const float log_h = std::max(column_h - controls_h - games_h - gap * 2.0f, 90.0f);

        const float calls_h = std::max(column_h * 0.56f, 120.0f);
        const float state_h = std::max(column_h - calls_h - gap, 120.0f);

        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(display);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(margin, margin));
        const ImGuiWindowFlags host =
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoBringToFrontOnFocus |
            ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;
        ImGui::Begin("steammock", nullptr, host);

        // Placed, not stacked: children flow, so each panel is given the corner
        // it belongs in rather than left to follow the one before it.
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        place("controls", origin, ImVec2(left_w, controls_h), [this]
              { draw_controls(); });
        place("games", ImVec2(origin.x, origin.y + controls_h + gap), ImVec2(left_w, games_h),
              [this]
              { draw_games(); });
        place("log", ImVec2(origin.x, origin.y + controls_h + games_h + gap * 2.0f),
              ImVec2(left_w, log_h), [this]
              { draw_log(); });
        place("calls", ImVec2(origin.x + left_w + gap, origin.y), ImVec2(right_w, calls_h),
              [this]
              { draw_calls(); });
        place("state", ImVec2(origin.x + left_w + gap, origin.y + calls_h + gap),
              ImVec2(right_w, state_h), [this]
              { draw_game_state(); });

        ImGui::PopStyleVar();
        ImGui::End();
    }

    template <typename Draw>
    static void place(const char* name, const ImVec2& position, const ImVec2& size, Draw body)
    {
        ImGui::SetCursorScreenPos(position);
        ImGui::BeginChild(name, size, ImGuiChildFlags_Borders);
        body();
        ImGui::EndChild();
    }

    // -- the server --------------------------------------------------------

    bool start()
    {
        steammock::Dispatcher dispatcher;
        std::string error;
        if (!steammock::Dispatcher::load_file(_scenario, dispatcher, error))
        {
            _status = error;
            return false;
        }

        ServerOptions options;
        options.host = _host;
        options.port = port_of(_port);
        options.transcript = _transcript;
        // Empty keeps nothing, the same as the console backend's own option: a window not
        // told where to keep state keeps none, and behaves as this harness did before there
        // was anywhere to keep it.
        options.state = _state;
        options.log_level = LogLevel::debug;
        // The server logs from its own threads, so the sink has to be safe to
        // call from any of them.
        options.log = [this](LogLevel, const std::string& message)
        {
            std::scoped_lock lock(_log_mutex);
            _log.push_back(message);
            if (_log.size() > kMaxLogLines)
            {
                _log.erase(_log.begin(),
                           _log.begin() + static_cast<std::ptrdiff_t>(kMaxLogLines / 4));
            }
        };

        _server = std::make_unique<Server>(std::move(dispatcher), std::move(options));
        if (!_server->start(error))
        {
            _server.reset();
            _status = error;
            return false;
        }

        // A new server means a new history.
        _calls.clear();
        _shown.clear();
        _shown_dirty = true;
        _tallies.clear();
        _function_order.clear();
        _tallies_dirty = false;
        _seen = 0;
        _games.clear();
        _selected.clear();
        _status = "listening on " + std::string(_host) + ":" + std::to_string(_server->port());
        return true;
    }

    void stop()
    {
        if (_server)
        {
            _server->stop();
            _status = "stopped: " + _server->summary();
            _server.reset();
        }
    }

    // Copies what the server has seen since the last frame. The cursor is what
    // keeps this proportional to the new calls rather than to all of them, sixty
    // times a second.
    void pull()
    {
        if (!_server)
        {
            return;
        }
        _games = _server->sessions();
        // Show a game's state without making the reader click for it: with one
        // game attached - the usual case - the interesting panel would otherwise
        // sit empty.
        if (_selected.empty() && !_games.empty())
        {
            _selected = _games.front().id;
        }
        // The server keeps a window of recent calls and forgets the oldest, so a cursor
        // that fell off the front of it is moved up to the start of the window rather
        // than left asking for records that no longer exist - which would hand the same
        // retained ones back on every frame and show them twice.
        _seen = std::max(_seen, _server->records_begin());
        std::vector<CallRecord> fresh = _server->records_since(_seen);
        // The cursor moves by what was actually taken rather than to wherever the
        // history has got to by now. A call that arrived between these two reads used
        // to be counted as read without ever having been copied, so it was missing from
        // the live list for the rest of the run - a row silently dropped, which is the
        // one thing a view of a call sequence must not do.
        _seen += fresh.size();
        for (CallRecord& record : fresh)
        {
            CallTally& tally = _tallies[record.call];
            ++tally.calls;
            if (record.answered)
            {
                ++tally.answered;
                tally.entry = entry_of(record);
            }
            tally.total_ms += record.ms;
            // ...and the row the filter lets through joins the index here, so the list
            // below does not have to be walked again on every frame that has new calls.
            if (_filter.PassFilter(record.call.c_str()))
            {
                _shown.push_back(_calls.size());
            }
            _calls.push_back(std::move(record));
        }
        if (!fresh.empty())
        {
            _tallies_dirty = true;
        }
        if (_calls.size() > kMaxCallRows)
        {
            const std::size_t excess = _calls.size() - kMaxCallRows;
            _calls.erase(_calls.begin(), _calls.begin() + static_cast<std::ptrdiff_t>(excess));
            // Every index in the list has moved, so it is built again on the next frame
            // rather than adjusted here.
            _shown_dirty = true;
        }
    }

    // -- panels ------------------------------------------------------------

    void draw_controls()
    {
        ImGui::SetNextItemWidth(140);
        ImGui::InputText("host", _host, sizeof(_host));
        ImGui::SetNextItemWidth(64);
        ImGui::InputText("port", _port, sizeof(_port));
        ImGui::SetNextItemWidth(-1);
        ImGui::InputText("scenario", _scenario, sizeof(_scenario));
        ImGui::TextDisabled("a port of 0 picks a free one");

        if (_server)
        {
            if (ImGui::Button("Stop"))
            {
                stop();
            }
        }
        else if (ImGui::Button("Start"))
        {
            start();
        }
        if (_server)
        {
            ImGui::SameLine();
            ImGui::Text("%zu call(s), %zu left to the stub's defaults, %zu overridden",
                        _server->call_count(), _server->unanswered_count(),
                        _server->override_count());
        }
        if (!_status.empty())
        {
            ImGui::TextWrapped("%s", _status.c_str());
        }
    }

    void draw_games()
    {
        panel_header("Games");
        if (_games.empty())
        {
            ImGui::TextDisabled("no game attached yet");
            ImGui::TextWrapped("Start the server, then run a game with the stub beside it.");
            return;
        }
        const ImGuiTableFlags flags =
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("games", 4, flags))
        {
            ImGui::TableSetupColumn("executable");
            ImGui::TableSetupColumn("pid");
            ImGui::TableSetupColumn("profile");
            ImGui::TableSetupColumn("state");
            ImGui::TableHeadersRow();

            for (const SessionSnapshot& game : _games)
            {
                // A game that has gone is still worth seeing: its calls are in
                // the history, and this is the state it was left with.
                const bool live = game.connected;
                if (!live)
                {
                    ImGui::PushStyleColor(ImGuiCol_Text,
                                          ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
                }
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                // The session id is what makes a row its own. Three copies of one
                // executable all label themselves the same, and ImGui routes hover
                // and clicks by ID: without this the three rows are one item, and a
                // new-enough ImGui says so out loud with an ID-conflict popup.
                ImGui::PushID(game.id.c_str());
                if (ImGui::Selectable(game.exe.c_str(), _selected == game.id,
                                      ImGuiSelectableFlags_SpanAllColumns))
                {
                    _selected = game.id;
                }
                if (ImGui::IsItemHovered())
                {
                    ImGui::SetTooltip("session %s, %zu call(s)", game.id.c_str(), game.call_count);
                }
                ImGui::PopID();
                ImGui::TableNextColumn();
                ImGui::Text("%lld", static_cast<long long>(game.pid));
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(game.profile.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%s, %zu call(s)", live ? "live" : "gone", game.call_count);
                if (!live)
                {
                    ImGui::PopStyleColor();
                }
            }
            ImGui::EndTable();
        }
    }

    // Views of the same run: one game in its own loop is enough to make the first of
    // them useless, because a call somebody polls every frame buries every other call in
    // the list - so the count comes first and the sequence second. The third is not a
    // view at all, but the one thing here a person *sets* rather than reads.
    void draw_calls()
    {
        panel_header("Calls");
        if (ImGui::BeginTabBar("call_views"))
        {
            if (ImGui::BeginTabItem("by function"))
            {
                draw_calls_by_function();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("live"))
            {
                draw_calls_live();
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("config"))
            {
                draw_config();
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }

    // Every call the game has made, one row per name. A list of a hundred calls
    // is a profile, and the end worth reading is the top, so the order is by how
    // often each was asked for.
    void draw_calls_by_function()
    {
        ImGui::SetNextItemWidth(180);
        if (_filter.Draw("filter"))
        {
            // The live tab builds its row index with this same filter, and the edit happens
            // while *this* tab is the one on screen - so nothing there sees a change this
            // frame. Without marking the index dirty, switching to "live" found no change and
            // no dirty flag and kept the old subset: the rows that no longer match stayed in
            // and the ones that now match were never added. A filter edited here is a filter
            // edited, whichever view was asked for.
            _shown_dirty = true;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%zu function(s)", _tallies.size());

        // Sorted when the counts change rather than every frame, so a game that
        // has flooded the history does not make the window sort it sixty times a
        // second to draw the same order.
        if (_tallies_dirty)
        {
            _tallies_dirty = false;
            _function_order.clear();
            _function_order.reserve(_tallies.size());
            for (const CallTallies::value_type& entry : _tallies)
            {
                _function_order.push_back(&entry);
            }
            // A map hands these back in name order, which is not the order this
            // panel is for; the name settles a tie so rows do not swap places
            // between frames while their counts are equal.
            std::sort(
                _function_order.begin(), _function_order.end(),
                [](const CallTallies::value_type* left, const CallTallies::value_type* right)
                {
                    if (left->second.calls != right->second.calls)
                    {
                        return left->second.calls > right->second.calls;
                    }
                    return left->first < right->first;
                });
        }

        const ImGuiTableFlags flags =
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("by_function", 2, flags, ImVec2(0, -1)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("function", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("calls", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableHeadersRow();

            // No clipper here, unlike the live list: the rows are the distinct
            // calls the game has made - a few dozen for a game that polls - where
            // that list is every call there has ever been.
            for (const CallTallies::value_type* entry : _function_order)
            {
                if (!_filter.PassFilter(entry->first.c_str()))
                {
                    continue;
                }
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(entry->first.c_str());
                if (ImGui::IsItemHovered())
                {
                    const CallTally& tally = entry->second;
                    ImGui::SetTooltip("%zu answered, %zu left to the stub\nmean %.3f ms",
                                      tally.answered, tally.calls - tally.answered,
                                      tally.calls == 0u
                                          ? 0.0
                                          : tally.total_ms / static_cast<double>(tally.calls));
                }
                ImGui::TableNextColumn();
                ImGui::Text("%zu", entry->second.calls);
            }
            ImGui::EndTable();
        }
    }

    // The calls in the order they were made, which is where a scenario or a
    // session's state gets read back.
    void draw_calls_live()
    {
        ImGui::SetNextItemWidth(180);
        const bool filter_changed = _filter.Draw("filter");
        ImGui::SameLine();
        ImGui::Checkbox("follow", &_follow);
        ImGui::SameLine();
        ImGui::TextDisabled("%zu seen", _calls.size());

        // The rows the filter lets through, so the clipper below can skip the
        // ones it does not - clipping the raw list would count hidden rows. Built
        // again only when the filter changes or when the list has been trimmed, and
        // added to in `pull()` otherwise: a frame with new calls used to walk the
        // whole history to find out that it had.
        if (filter_changed || _shown_dirty)
        {
            _shown_dirty = false;
            _shown.clear();
            for (std::size_t index = 0; index < _calls.size(); ++index)
            {
                if (_filter.PassFilter(_calls[index].call.c_str()))
                {
                    _shown.push_back(index);
                }
            }
        }

        const ImGuiTableFlags flags =
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("calls", 4, flags, ImVec2(0, -1)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("seq", ImGuiTableColumnFlags_WidthFixed, 44);
            ImGui::TableSetupColumn("call", ImGuiTableColumnFlags_WidthStretch, 3.0f);
            ImGui::TableSetupColumn("via / ms", ImGuiTableColumnFlags_WidthFixed, 92);
            ImGui::TableSetupColumn("answer", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableHeadersRow();

            // Read *inside* the table, which is where the scrolling is. The table owns an
            // inner window of its own (ImGuiTableFlags_ScrollY) and it is sized to fill the
            // child it sits in (ImVec2(0, -1)), so the child never overflows - which is why
            // asking before BeginTable read 0 of 0, made `at_bottom` always true, and with
            // `follow` on re-scrolled to the bottom every frame while somebody was trying to
            // read further up.
            //
            // Scrolling to the bottom is only wanted when the view is already there.
            const bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;

            // Only the rows on screen are drawn, so a game that has made tens of
            // thousands of calls still scrolls smoothly.
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(_shown.size()));
            while (clipper.Step())
            {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row)
                {
                    const CallRecord& record = _calls[_shown[static_cast<std::size_t>(row)]];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%lld", static_cast<long long>(record.seq));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(record.call.c_str());
                    if (ImGui::IsItemHovered())
                    {
                        ImGui::SetTooltip("args %s\nret  %s%s", record.args.dump().c_str(),
                                          record.ret.dump().c_str(), out_suffix(record).c_str());
                    }
                    ImGui::TableNextColumn();
                    ImGui::Text("%s %.3f", record.via.c_str(), record.ms);
                    ImGui::TableNextColumn();
                    if (record.answered)
                    {
                        ImGui::TextUnformatted(record.ret.dump().c_str());
                    }
                    else
                    {
                        ImGui::TextDisabled("left to the stub");
                    }
                }
            }
            if (_follow && at_bottom && !_shown.empty())
            {
                ImGui::SetScrollHereY(1.0f);
            }
            ImGui::EndTable();
        }
    }

    void draw_game_state()
    {
        panel_header("Game state");
        const SessionSnapshot* game = selected();
        if (game == nullptr)
        {
            ImGui::TextDisabled("select a game above");
            ImGui::TextWrapped(
                "This is where a game's identity, stats and achievements will be editable while it "
                "runs - the same state the scenario seeded, and the same state the backend answers "
                "from.");
            return;
        }

        ImGui::Text("session %s", game->id.c_str());
        ImGui::Text("%s, pid %lld, %s", game->exe.c_str(), static_cast<long long>(game->pid),
                    game->arch.c_str());
        ImGui::Text("profile '%s'", game->profile.c_str());
        ImGui::TextDisabled("steam id %llu", static_cast<unsigned long long>(game->steam_id));

        // The invite the live view sends: from the room this game is standing in, to one
        // of the other live identities. A friend is the only thing the world will address
        // an invite to, so a row that is not one says why it cannot be picked.
        if (game->lobby == 0)
        {
            ImGui::TextDisabled("Not in a lobby, so there is no room to invite into.");
        }
        else
        {
            ImGui::Text("Lobby %llu", static_cast<unsigned long long>(game->lobby));
            if (_server)
            {
                for (const SessionSnapshot& other : _games)
                {
                    if (other.id == game->id || !other.connected)
                    {
                        continue;
                    }
                    const bool is_friend =
                        std::any_of(game->friends.begin(), game->friends.end(),
                                    [&other](const steammock::FriendSnapshot& friend_entry)
                                    { return friend_entry.steam_id == other.steam_id; });
                    ImGui::PushID(other.id.c_str());
                    if (is_friend && other.lobby != game->lobby)
                    {
                        if (ImGui::Button(("Invite " + other.profile).c_str()))
                        {
                            _status = _server->invite_to_current_lobby(game->id, other.steam_id)
                                          ? "invitation sent to " + other.profile
                                          : "could not invite " + other.profile;
                        }
                    }
                    else
                    {
                        ImGui::BeginDisabled();
                        ImGui::Button(("Invite " + other.profile).c_str());
                        ImGui::EndDisabled();
                        ImGui::SameLine();
                        ImGui::TextDisabled("%s", !is_friend ? "not a friend of this profile"
                                                             : "already in the lobby");
                    }
                    ImGui::PopID();
                }
            }
        }

        // An invitation the other way: the live view plays a friend from the profile so the
        // card and the accept path can be tried with one game attached. A friend is the only
        // identity the world will address an invite from, and the endpoint it names is a
        // dummy - nothing is expected to join it. Which friend is not the player's to choose
        // here - none of them are connected - so the first one in the profile stands for
        // them all.
        ImGui::Separator();
        ImGui::TextUnformatted("Test invite");
        if (!game->connected)
        {
            ImGui::TextDisabled("The game has gone, so an invitation would have nowhere to land.");
        }
        else if (game->friends.empty())
        {
            ImGui::TextDisabled("This profile has no friends, so there is nobody to invite you.");
        }
        else
        {
            const FriendSnapshot& inviter = game->friends.front();
            if (_server && ImGui::Button("Send test invite"))
            {
                _status = _server->send_test_invite(game->id, inviter.steam_id)
                              ? "test invitation sent from " + inviter.persona_name
                              : "could not send a test invitation from " + inviter.persona_name;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("as %s", inviter.persona_name.c_str());
            ImGui::TextDisabled(
                game->overlay.enabled
                    ? "No client of its own: accepting names a dummy room, not a real lobby."
                    : "This profile disables the overlay, so no card is drawn - the game is "
                      "still told about the invite.");
        }

        // The target-side reactions the live view can make happen on demand: the same
        // callbacks the correct flow would produce, without the flow, and with the state
        // the game will ask about afterwards kept in step.
        ImGui::Separator();
        if (ImGui::CollapsingHeader("Test events", ImGuiTreeNodeFlags_DefaultOpen))
        {
            if (game->achievements.empty())
            {
                ImGui::TextDisabled("This profile has no achievements to unlock.");
            }
            else
            {
                const Achievement* chosen = nullptr;
                for (const Achievement& achievement : game->achievements)
                {
                    if (achievement.name == _test_achievement)
                    {
                        chosen = &achievement;
                        break;
                    }
                }
                if (chosen == nullptr)
                {
                    chosen = &game->achievements.front();
                    _test_achievement = chosen->name;
                }
                ImGui::SetNextItemWidth(220);
                if (ImGui::BeginCombo("achievement", chosen->name.c_str()))
                {
                    for (const Achievement& achievement : game->achievements)
                    {
                        const bool selected = achievement.name == chosen->name;
                        const std::string label =
                            achievement.name + (achievement.achieved ? " (achieved)" : "");
                        if (ImGui::Selectable(label.c_str(), selected))
                        {
                            _test_achievement = achievement.name;
                        }
                        if (selected)
                        {
                            ImGui::SetItemDefaultFocus();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::SameLine();
                if (_server && ImGui::Button("Unlock achievement"))
                {
                    _status = _server->test_unlock_achievement(game->id, chosen->name)
                                  ? "unlocked " + chosen->name
                                  : "could not unlock " + chosen->name;
                }
            }

            if (game->lobby == 0)
            {
                ImGui::TextDisabled("Lobby events need the game to be in a lobby.");
            }
            else
            {
                const FriendSnapshot* absent = nullptr;
                const FriendSnapshot* present = nullptr;
                for (const FriendSnapshot& friend_entry : game->friends)
                {
                    if (!friend_entry.in_current_lobby && absent == nullptr)
                    {
                        absent = &friend_entry;
                    }
                    if (friend_entry.in_current_lobby && present == nullptr)
                    {
                        present = &friend_entry;
                    }
                }
                ImGui::BeginDisabled(_server == nullptr || absent == nullptr);
                if (_server != nullptr &&
                    ImGui::Button(absent != nullptr
                                      ? ("Add " + absent->persona_name + " to lobby").c_str()
                                      : "Add friend to lobby"))
                {
                    _status = _server->test_lobby_friend_join(game->id)
                                  ? "friend joined the lobby"
                                  : "could not add a friend to the lobby";
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                ImGui::BeginDisabled(_server == nullptr || present == nullptr);
                if (_server != nullptr &&
                    ImGui::Button(present != nullptr
                                      ? ("Remove " + present->persona_name).c_str()
                                      : "Remove friend"))
                {
                    _status = _server->test_lobby_friend_leave(game->id)
                                  ? "friend left the lobby"
                                  : "could not remove a friend from the lobby";
                }
                ImGui::EndDisabled();
                ImGui::SameLine();
                if (_server && ImGui::Button("Kick me"))
                {
                    _status = _server->test_lobby_kick(game->id) ? "kicked from the lobby"
                                                                 : "could not kick";
                }
            }

            if (_server && ImGui::Button("Disconnect from Steam"))
            {
                _status = _server->test_steam_connection(game->id, false) ? "Steam disconnected"
                                                                          : "could not disconnect";
            }
            ImGui::SameLine();
            if (_server && ImGui::Button("Reconnect to Steam"))
            {
                _status = _server->test_steam_connection(game->id, true) ? "Steam reconnected"
                                                                         : "could not reconnect";
            }
            if (!game->friends.empty())
            {
                const FriendSnapshot& friend_entry = game->friends.front();
                if (_server &&
                    ImGui::Button(("P2P request from " + friend_entry.persona_name).c_str()))
                {
                    _status = _server->test_p2p_request(game->id, friend_entry.steam_id)
                                  ? "P2P request sent from " + friend_entry.persona_name
                                  : "could not send a P2P request";
                }
            }

            if (_server && ImGui::Button("Screenshot request"))
            {
                Json event = Json::object();
                event["event"] = Json("ScreenshotRequested_t");
                event["in"] = Json::object();
                _status = _server->inject_event(game->id, std::move(event))
                              ? "screenshot requested"
                              : "could not request a screenshot";
            }
            ImGui::SameLine();
            if (_server && ImGui::Button("Shutdown"))
            {
                Json event = Json::object();
                event["event"] = Json("SteamShutdown_t");
                event["in"] = Json::object();
                _status = _server->inject_event(game->id, std::move(event))
                              ? "shutdown sent"
                              : "could not send shutdown";
            }

            ImGui::Separator();
            ImGui::TextDisabled("Any other callback: its name and the fields of `in`.");
            ImGui::SetNextItemWidth(220);
            ImGui::InputText("##event_name", _event_name, sizeof(_event_name));
            ImGui::InputTextMultiline("##event_fields", _event_fields, sizeof(_event_fields),
                                      ImVec2(-1.0f, 56.0f));
            if (_server && ImGui::Button("Send event"))
            {
                const Json fields = Json::parse(_event_fields, nullptr, false);
                if (fields.is_discarded() || !fields.is_object())
                {
                    _status = "event fields are not a JSON object";
                }
                else
                {
                    Json event = Json::object();
                    event["event"] = Json(std::string(_event_name));
                    event["in"] = fields;
                    _status = _server->inject_event(game->id, std::move(event))
                                  ? std::string("event sent: ") + _event_name
                                  : "could not send the event";
                }
            }
        }

        const ImGuiTableFlags flags = ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg;
        if (ImGui::BeginTable("stats", 2, flags))
        {
            ImGui::TableSetupColumn("stat");
            ImGui::TableSetupColumn("value");
            ImGui::TableHeadersRow();
            for (const auto& [stat_name, stat_value] : game->stats)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(stat_name.c_str());
                ImGui::TableNextColumn();
                ImGui::Text("%lld", static_cast<long long>(stat_value));
            }
            ImGui::EndTable();
        }
        if (ImGui::BeginTable("achievements", 2, flags))
        {
            ImGui::TableSetupColumn("achievement");
            ImGui::TableSetupColumn("unlocked");
            ImGui::TableHeadersRow();
            for (const steammock::Achievement& achievement : game->achievements)
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(achievement.name.c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(achievement.achieved ? "yes" : "no");
            }
            ImGui::EndTable();
        }
    }

    void draw_log()
    {
        panel_header("Log");
        const bool at_bottom = ImGui::GetScrollY() >= ImGui::GetScrollMaxY() - 1.0f;

        // Copied out under the lock, then drawn: the server's threads should
        // never wait on the window's drawing.
        std::vector<std::string> lines;
        {
            std::scoped_lock lock(_log_mutex);
            lines = _log;
        }
        for (const std::string& line : lines)
        {
            ImGui::TextUnformatted(line.c_str());
        }
        if (at_bottom)
        {
            ImGui::SetScrollHereY(1.0f);
        }
    }

    // -- helpers -----------------------------------------------------------

    const SessionSnapshot* selected() const
    {
        for (const SessionSnapshot& game : _games)
        {
            if (game.id == _selected)
            {
                return &game;
            }
        }
        return nullptr;
    }

    // The list as it is drawn: the calls the filter lets through, each under a header for its
    // interface. Sorted by interface and then by name, because a header only means anything when
    // the rows under it are that interface's and no others.
    std::vector<ConfigRow> config_rows(const SurfaceCall* calls, std::size_t exported) const
    {
        std::vector<const SurfaceCall*> matches;
        for (std::size_t index = 0; index < exported; ++index)
        {
            // The name and the signature both go through the filter, so "pchName" and "float*"
            // each find the calls that take one - which is how a person picks a row out of 1,125.
            std::string filterable(calls[index].name);
            filterable += call_signature(calls[index]);
            if (!_known_filter.PassFilter(filterable.c_str()))
            {
                continue;
            }
            if (_only_overridden && scoped_entry(calls[index].name) == nullptr &&
                declared_entry(calls[index].name) == nullptr)
            {
                continue;
            }
            matches.push_back(&calls[index]);
        }
        std::sort(matches.begin(), matches.end(),
                  [](const SurfaceCall* left, const SurfaceCall* right)
                  {
                      const int by_interface =
                          std::strcmp(left->interface_name, right->interface_name);
                      if (by_interface != 0)
                      {
                          return by_interface < 0;
                      }
                      return std::strcmp(left->name, right->name) < 0;
                  });

        std::vector<ConfigRow> rows;
        rows.reserve(matches.size() + 32u);
        const char* group = nullptr;
        for (const SurfaceCall* call : matches)
        {
            if (group == nullptr || std::strcmp(group, call->interface_name) != 0)
            {
                group = call->interface_name;
                // A call with no interface is one of the top-level entry points, which are a
                // group of their own rather than a heading with nothing under it.
                rows.push_back(ConfigRow{nullptr, group[0] == '\0' ? "top level" : group});
            }
            rows.push_back(ConfigRow{call, nullptr});
        }
        return rows;
    }

    // The config tab: one row per call the stub exports, each answer editable where it
    // stands.
    //
    // One row per *name* is the whole reason this is a tab of its own. A call somebody polls
    // every frame is one row in the live list for every time it was made, so a control there
    // says "this call, this time" - which is not what an override is. Here the row and the
    // thing being set are the same thing, and every call the stub can send has a row whether
    // the game has asked for it yet or not.
    void draw_config()
    {
        ImGui::SetNextItemWidth(180);
        _known_filter.Draw("filter");
        ImGui::SameLine();
        ImGui::Checkbox("set only", &_only_overridden);
        ImGui::SameLine();
        // The scope: which identity the entries this tab sets answer for. "every game" is the empty
        // name, so this is the tab as it was before a scope existed, with one more chooser on it.
        ImGui::TextUnformatted("for");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(160);
        if (ImGui::BeginCombo("##scope", scope_name().c_str()))
        {
            if (ImGui::Selectable("every game", _scope.empty()))
            {
                _scope.clear();
            }
            for (const std::string& profile : scope_choices())
            {
                if (ImGui::Selectable(profile.c_str(), _scope == profile))
                {
                    _scope = profile;
                }
            }
            ImGui::EndCombo();
        }

        // Taken once a frame rather than once a row: the server hands the overrides back by
        // value, and asking 1,125 times a frame to look at two of them is not worth doing. Both
        // rungs are taken: what the keyboard set, and what the file declared underneath it.
        _in_force = overrides();
        _declared = scenario_overrides();

        std::size_t exported = 0;
        const SurfaceCall* calls = steammock::api_surface_calls(exported);

        // The rows to draw, with a header wherever the interface changes. A flat list of 1,125
        // names is a list nobody reads: the interface is what a game's own code names, so the
        // surface is shown under the same headings a person already has in mind.
        const std::vector<ConfigRow> rows = config_rows(calls, exported);
        std::size_t listed = 0;
        for (const ConfigRow& row : rows)
        {
            listed += row.call == nullptr ? 0u : 1u;
        }

        ImGui::TextDisabled("%zu of %zu exported call(s), %zu overridden for %s", listed, exported,
                            scoped_count(), scope_name().c_str());
        if (declared_count() != 0u)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(%zu set by the file)", declared_count());
        }
        if (elsewhere_count() != 0u)
        {
            ImGui::SameLine();
            ImGui::TextDisabled("(%zu for another game)", elsewhere_count());
        }
        if (!_override_note.empty())
        {
            ImGui::TextWrapped("%s", _override_note.c_str());
        }

        const ImGuiTableFlags flags =
            ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY;
        if (ImGui::BeginTable("exported_calls", 4, flags))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("call", ImGuiTableColumnFlags_WidthStretch, 2.6f);
            ImGui::TableSetupColumn("signature", ImGuiTableColumnFlags_WidthStretch, 3.4f);
            ImGui::TableSetupColumn("answers now", ImGuiTableColumnFlags_WidthStretch, 1.8f);
            ImGui::TableSetupColumn("override", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableHeadersRow();

            // The rows off screen are not drawn, and the height is handed in rather than
            // measured: a row holds a text box while it is being edited and a line of text
            // while it is not, and the table must not learn its height from whichever of the
            // two it happened to see first.
            const float row = ImGui::GetFrameHeightWithSpacing();
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(rows.size()), row);
            while (clipper.Step())
            {
                for (int at = clipper.DisplayStart; at < clipper.DisplayEnd; ++at)
                {
                    const ConfigRow& entry = rows[static_cast<std::size_t>(at)];
                    if (entry.call == nullptr)
                    {
                        ImGui::TableNextRow();
                        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, ImGui::GetColorU32(
                                                                              ImGuiCol_TableHeaderBg));
                        ImGui::TableNextColumn();
                        ImGui::TextDisabled("%s", entry.group);
                        continue;
                    }
                    const SurfaceCall& call = *entry.call;
                    // A name is unique in this table, so it is the row's identity - the one
                    // thing the live list's rows could not offer.
                    ImGui::PushID(call.name);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(call.name);
                    // The mark the surface table carries: this one name is the wire spelling of
                    // more than one slot, so an override here covers every one of them. Saying
                    // it beside the name is the whole of what can be shown without the stub
                    // telling the backend which slot it called.
                    if (call.overloads > 1u)
                    {
                        ImGui::SameLine();
                        ImGui::TextDisabled("x%zu", call.overloads);
                        if (ImGui::IsItemHovered())
                        {
                            ImGui::SetTooltip(
                                "the SDK declares this method %zu times in one interface version, and\n"
                                "a C function cannot be overloaded: all %zu travel under this name.\n"
                                "An override here covers every one of them.",
                                call.overloads, call.overloads);
                        }
                    }
                    // The signature is the row's second column rather than a suffix on the name,
                    // because a long name fills the first cell and ImGui clips whatever follows
                    // it: a suffix on `SteamAPI_ISteamMatchmakingPingResponse` is never drawn at
                    // all. Two overloads of one method differ only in these types, so a row
                    // without one does not say which call it is.
                    ImGui::TableNextColumn();
                    ImGui::TextDisabled("%s", call_signature(call).c_str());
                    ImGui::TableNextColumn();
                    draw_answers_now(call.name);
                    ImGui::TableNextColumn();
                    draw_inline_entry(call);
                    ImGui::PopID();
                }
            }
            ImGui::EndTable();
        }
        ImGui::TextDisabled(
            "click an override to edit it: Enter sets it, and an empty box takes it off. `for` "
            "above is which game the entries written here answer for, and the file's own entries "
            "are shown here too, marked as the file's");
    }

    // The entry a list holds for one scope and call, or nullptr.
    const Json* at_scope(const Overrides::List& list, const std::string& scope,
                         const std::string& call) const
    {
        for (const auto& entry : list)
        {
            if (std::get<0>(entry) == scope && std::get<1>(entry) == call)
            {
                return &std::get<2>(entry);
            }
        }
        return nullptr;
    }

    // The first entry a list holds for this call under some *other* scope, and which scope that is.
    std::pair<std::string, const Json*> other_scope(const Overrides::List& list,
                                                    const std::string& call) const
    {
        for (const auto& entry : list)
        {
            const std::string& profile = std::get<0>(entry);
            if (profile != _scope && std::get<1>(entry) == call)
            {
                return {profile, &std::get<2>(entry)};
            }
        }
        return {std::string(), nullptr};
    }

    // What the two rungs hold for the identity being looked at. The keyboard's set is the one the
    // cell edits; the file's is what a game on this identity gets when the keyboard has said
    // nothing, so a row shows both.
    const Json* scoped_entry(const std::string& call) const
    {
        return at_scope(_in_force, _scope, call);
    }

    const Json* declared_entry(const std::string& call) const
    {
        return at_scope(_declared, _scope, call);
    }

    // How many entries of a list answer for the identity being looked at: what the header says out
    // loud, rather than making a person count rows.
    std::size_t entries_for(const Overrides::List& list) const
    {
        std::size_t count = 0;
        for (const auto& entry : list)
        {
            count += std::get<0>(entry) == _scope ? 1u : 0u;
        }
        return count;
    }

    std::size_t scoped_count() const { return entries_for(_in_force); }
    std::size_t declared_count() const { return entries_for(_declared); }
    std::size_t elsewhere_count() const
    {
        return _in_force.size() + _declared.size() - scoped_count() - declared_count();
    }

    // An identity as the tab says it: the profile's name, or the words for every game in the run.
    static std::string scope_words(const std::string& scope)
    {
        return scope.empty() ? std::string("every game") : scope;
    }

    std::string scope_name() const { return scope_words(_scope); }

    // The identities the chooser offers: what the scenario declares, what is connected now, and
    // what an entry already names - so a scope does not vanish from the list when the game it was
    // set for leaves the run.
    std::vector<std::string> scope_choices() const
    {
        std::set<std::string> names;
        if (_server)
        {
            for (const std::string& profile : _server->profile_names())
            {
                names.insert(profile);
            }
        }
        for (const SessionSnapshot& game : _games)
        {
            names.insert(game.profile);
        }
        for (const Overrides::List* list : {&_in_force, &_declared})
        {
            for (const auto& entry : *list)
            {
                names.insert(std::get<0>(entry));
            }
        }
        names.erase(std::string());
        return {names.begin(), names.end()};
    }

    // What a row says when nothing is set for this identity at all. The entry written for every
    // game is the one that answers it, so that comes first - the live one, then the file's, which
    // is the order the rungs are asked in. An entry for another identity does not answer this game
    // at all, and comes last as the thing a reader still wants to know about.
    std::string hint_for(const std::string& call) const
    {
        if (const Json* every_game = at_scope(_in_force, std::string(), call);
            every_game != nullptr)
        {
            return "every game: " + every_game->dump();
        }
        if (const Json* declared = at_scope(_declared, std::string(), call); declared != nullptr)
        {
            return "the file for every game: " + declared->dump();
        }
        const auto live = other_scope(_in_force, call);
        if (live.second != nullptr)
        {
            return scope_words(live.first) + ": " + live.second->dump();
        }
        const auto file = other_scope(_declared, call);
        if (file.second != nullptr)
        {
            return "the file for " + scope_words(file.first) + ": " + file.second->dump();
        }
        return "not set";
    }

    // What the call gave this run, beside the cell a person edits, so the decision is made
    // next to the evidence. "never asked" is said out loud rather than left blank: a call the
    // game has not reached is exactly the one an override is often being written for.
    void draw_answers_now(const std::string& name) const
    {
        const auto tally = _tallies.find(name);
        if (tally == _tallies.end() || tally->second.entry.empty())
        {
            ImGui::TextDisabled("never asked");
            return;
        }
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextUnformatted(tally->second.entry.c_str());
        ImGui::PopStyleColor();
    }

    // The override, edited where it stands. One buffer is enough because one row is open at a
    // time, and what the box holds when it opens is the answer already set, or the one this
    // run saw the call give, or the value its own return kind calls "nothing happened" - so
    // the usual edit is one field changed rather than an entry written from nothing.
    void draw_inline_entry(const SurfaceCall& call)
    {
        // The keyboard's entry for this identity is what the box edits. The file's is what a game
        // on this identity gets when the keyboard has said nothing, so a row shows it too, and
        // clicking it offers to set the same answer from here.
        const Json* live = scoped_entry(call.name);
        const Json* declared = live != nullptr ? nullptr : declared_entry(call.name);
        const bool set = live != nullptr;

        if (_editing != call.name)
        {
            if (!set)
            {
                ImGui::PushStyleColor(ImGuiCol_Text,
                                      ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
            }
            // Caught before the pointer is handed to the selectable: `shown` has to outlive the
            // call that draws it.
            const std::string shown =
                live != nullptr ? live->dump()
                                : (declared != nullptr ? "the file: " + declared->dump()
                                                       : hint_for(call.name));
            const bool clicked = ImGui::Selectable(shown.c_str());
            if (!set)
            {
                ImGui::PopStyleColor();
            }
            if (clicked)
            {
                begin_inline(call, live != nullptr ? live->dump()
                                                   : (declared != nullptr ? declared->dump()
                                                                          : std::string()));
            }
            return;
        }

        if (_focus_edit)
        {
            _focus_edit = false;
            // The row was just clicked, so the caret belongs in this box rather than wherever
            // the keyboard was pointed before.
            ImGui::SetKeyboardFocusHere();
        }
        ImGui::SetNextItemWidth(-1.0f);
        const bool entered = ImGui::InputText("##entry", _edit_text, sizeof(_edit_text),
                                              ImGuiInputTextFlags_EnterReturnsTrue);
        const bool left = ImGui::IsItemDeactivated();
        if (entered)
        {
            apply_inline(call);
        }
        else if (left)
        {
            _editing.clear(); // clicked away, or Escape: nothing was changed
        }
    }

    // Opens a row for editing. What the box holds is the override already set, or - when
    // there is none - the answer this run saw the call give, or the value its own return kind
    // calls "nothing happened". So the usual edit is one field changed rather than an entry
    // written from nothing.
    void begin_inline(const SurfaceCall& call, const std::string& already_set)
    {
        _editing = call.name;
        _override_note.clear();
        const std::string start = already_set.empty() ? suggested_entry(call) : already_set;
        std::snprintf(_edit_text, sizeof(_edit_text), "%s", start.c_str());
        _focus_edit = true;
    }

    // An empty box is how an override comes off. That is one control fewer than a Clear
    // button, and the same spelling an empty entry already means to the server.
    void apply_inline(const SurfaceCall& call)
    {
        _editing.clear();
        _override_note.clear();
        if (!_server)
        {
            _override_note = "the server is not running, so there is nothing to override";
            return;
        }
        const std::string text(_edit_text);
        if (text.find_first_not_of(" \t") == std::string::npos)
        {
            _server->clear_override(_scope, call.name);
            _override_note =
                std::string("no override on ") + call.name + " for " + scope_name() + " any more";
            return;
        }
        // Parsed without exceptions, because this is somebody's typing and a half-finished
        // entry arrives here every time.
        const Json entry = Json::parse(text, nullptr, false);
        if (entry.is_discarded() || !entry.is_object())
        {
            _override_note = std::string(call.name) + ": that is not an entry, so nothing changed";
            return;
        }
        _server->set_override(_scope, call.name, entry);
        _override_note = std::string("overriding ") + call.name + " for " + scope_name();
    }

    // What the box starts from when nothing is set: what this run saw the call give, or the
    // value its own return kind calls "nothing happened".
    std::string suggested_entry(const SurfaceCall& call) const
    {
        const auto tally = _tallies.find(call.name);
        if (tally != _tallies.end() && !tally->second.entry.empty())
        {
            return tally->second.entry;
        }
        return default_entry_for(call.returns);
    }

    // What the server is holding, and what the file declared under it. Asked for rather than kept
    // here: the server owns both, and a copy in the window would be a second answer to what is in
    // force.
    Overrides::List overrides() const { return _server ? _server->overrides() : Overrides::List(); }

    Overrides::List scenario_overrides() const
    {
        return _server ? _server->scenario_overrides() : Overrides::List();
    }

    char _host[64] = {};
    // The port the stub and the backend default to, because the whole point of the
    // window is to be started and then forgotten while a game is run beside it. A
    // port of 0 - whatever is free - is there for running two of these at once, and
    // the field says so.
    char _port[8] = {};
    char _scenario[512] = "scenarios/example.json";

    // Empty keeps no transcript, exactly as the console backend's own option does. A window
    // is lovely and a script still needs something to read: the rig that runs clients beside
    // this learns the lobby id from a transcript, and has nowhere else to learn it.
    char _transcript[512] = {};

    // And empty keeps no state, the same way. A run pointed at a file keeps what its games
    // write and starts from what the last run left there; without one, nothing is kept and
    // the window is exactly what it was before this existed.
    char _state[512] = {};

    std::unique_ptr<Server> _server;
    // One topmost window per game whose overlay is open, placed over that game.
    steammock::OverlayWindows _overlays;
    std::string _status;

    std::size_t _seen = 0;
    std::vector<CallRecord> _calls;
    std::vector<std::size_t> _shown;
    // Set when `_calls` loses its oldest rows, which moves every index in `_shown`.
    bool _shown_dirty = true;
    // What the "by function" view draws, and the order it draws it in: pointers
    // into the map, which a node-based container keeps valid as calls arrive.
    CallTallies _tallies;
    std::vector<const CallTallies::value_type*> _function_order;
    bool _tallies_dirty = false;
    std::vector<SessionSnapshot> _games;
    std::string _selected;
    // The test events section: the achievement its unlock button acts on, and the last
    // custom callback entered. The achievement is re-defaulted to the profile's first
    // whenever the stored name is not in the game being drawn.
    std::string _test_achievement;
    char _event_name[128] = "ScreenshotRequested_t";
    char _event_fields[512] = "{}";

    ImGuiTextFilter _filter;
    bool _follow = true;
    bool _start_on_launch = false;

    // The config tab: the filter over the exported calls, the overrides taken once a frame so
    // that a row can look itself up, the identity those overrides are being set for, and one row
    // at a time open for editing - which is why one buffer is enough for the entry being typed.
    // `_only_overridden` is how what is in force is read in one place rather than hunted for
    // among 1,125 rows.
    ImGuiTextFilter _known_filter;
    // Every override the server holds and every one the file declares, both as (profile, call,
    // entry), taken once a frame. Copies: the server owns them, and a window that kept its own
    // copy would be a second answer to what is in force. The scope is empty for the overrides
    // that apply to every game in the run.
    Overrides::List _in_force;
    Overrides::List _declared;
    std::string _scope;
    std::string _editing;
    char _edit_text[512] = {};
    bool _focus_edit = false;
    bool _only_overridden = false;
    std::string _override_note;

    std::mutex _log_mutex;
    std::vector<std::string> _log;
};

// A window that fits the display it is opened on: asking for 1280x780 on a
// smaller desktop gets a window with its own panels cut off.
void window_size_for_display(int& width, int& height)
{
    width = 1280;
    height = 780;
    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    if (monitor == nullptr)
    {
        return;
    }
    int area_x = 0;
    int area_y = 0;
    int area_w = 0;
    int area_h = 0;
    glfwGetMonitorWorkarea(monitor, &area_x, &area_y, &area_w, &area_h);
    if (area_w > 0 && area_h > 0)
    {
        width = std::min(width, std::max(area_w - 80, 640));
        height = std::min(height, std::max(area_h - 120, 480));
    }
}

} // namespace

int run(int argc, char** argv)
{
    LiveView view;
    for (int index = 1; index < argc; ++index)
    {
        const std::string argument = argv[index];
        if (argument == "--scenario" && index + 1 < argc)
        {
            view.set_scenario(argv[++index]);
        }
        else if (argument == "--host" && index + 1 < argc)
        {
            view.set_host(argv[++index]);
        }
        else if (argument == "--port" && index + 1 < argc)
        {
            view.set_port(argv[++index]);
        }
        else if (argument == "--start")
        {
            view.set_start(true);
        }
        else if (argument == "--transcript" && index + 1 < argc)
        {
            // The same server is behind this window, so the same transcript is worth having:
            // it is what a script driving a run reads.
            view.set_transcript(argv[++index]);
        }
        else if (argument == "--state" && index + 1 < argc)
        {
            // And the same state file, for the same reason: the window and the console
            // backend drive one Server, and a run that keeps state should keep it whichever
            // front end started it.
            view.set_state(argv[++index]);
        }
    }

    if (glfwInit() != GLFW_TRUE)
    {
        std::fprintf(stderr,
                     "steammock_gui: cannot open a window (is a GPU and driver present?)\n");
        return 2;
    }
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 3);
    glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);

    int window_w = 0;
    int window_h = 0;
    window_size_for_display(window_w, window_h);
    GLFWwindow* window = glfwCreateWindow(window_w, window_h, "SteamMock", nullptr, nullptr);
    if (window == nullptr)
    {
        std::fprintf(stderr, "steammock_gui: cannot create the window\n");
        glfwTerminate();
        return 2;
    }
    glfwMakeContextCurrent(window);
    glfwSwapInterval(1); // draw at the display's rate, not the GPU's

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::StyleColorsDark();
    // The panels are laid out from the window they are given, so there is no
    // arrangement worth remembering - and a leftover imgui.ini would restore
    // geometry computed for a different window size.
    ImGui::GetIO().IniFilename = nullptr;
    ImGui_ImplGlfw_InitForOpenGL(window, true);
    ImGui_ImplOpenGL3_Init("#version 330");

    // Declared after the backends are up, so it covers the frame loop and everything that
    // can throw inside it - `view.draw()` allocates every frame, and a std::bad_alloc out of
    // it used to leave `main`'s catch handing back a return code with the window, the GL
    // context and the ImGui context still open and `glfwTerminate()` never run. The window is
    // released on every way out of this function now, not only the one where the loop ended
    // by itself.
#if defined(_WIN32)
    // Shift+Tab while the game has focus, which is where Steam's overlay hears it. The
    // hook only sets a flag; the frame loop is what opens or closes the overlay.
    HHOOK overlay_hook =
        SetWindowsHookExW(WH_KEYBOARD_LL, overlay_hotkey_proc, GetModuleHandleW(nullptr), 0);
#endif
    struct LiveViewCleanup
    {
        GLFWwindow* window;
        LiveView* view;
#if defined(_WIN32)
        HHOOK overlay_hook;
#endif
        ~LiveViewCleanup()
        {
#if defined(_WIN32)
            if (overlay_hook != nullptr)
            {
                UnhookWindowsHookEx(overlay_hook);
            }
#endif
            // The overlay windows and their ImGui contexts are the live view's, and
            // they have to go before the GLFW they were made from does.
            view->shutdown_overlays();
            ImGui_ImplOpenGL3_Shutdown();
            ImGui_ImplGlfw_Shutdown();
            ImGui::DestroyContext();
            glfwDestroyWindow(window);
            glfwTerminate();
        }
#if defined(_WIN32)
    } cleanup{window, &view, overlay_hook};
#else
    } cleanup{window, &view};
#endif

    while (glfwWindowShouldClose(window) == 0)
    {
        glfwPollEvents();
        if (g_overlay_hotkey.exchange(false))
        {
            view.toggle_overlay();
        }
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();

        view.draw();

        ImGui::Render();
        int width = 0;
        int height = 0;
        glfwGetFramebufferSize(window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.09f, 0.09f, 0.11f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(window);

        // One page per game, each in its own topmost window over that game's frame.
        // The live view owns them because it is the process with a GL context, but
        // they are not part of this window: two clients never share one overlay.
        view.sync_overlays();
        view.render_overlays();
    }

    return 0;
}

// The window is the one thing here that allocates on a path nothing catches, and an
// exception escaping `main` says nothing at all. Say what happened instead.
int main(int argc, char** argv)
{
    try
    {
        return run(argc, argv);
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "steammock_gui: unexpected failure (%s)\n", error.what());
        return 2;
    }
    catch (...)
    {
        std::fprintf(stderr, "steammock_gui: unexpected failure\n");
        return 2;
    }
}
