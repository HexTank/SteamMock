#include "overlay_window.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3.h>
#include <GLFW/glfw3native.h>
#include <windows.h>

#include <imgui.h>
#include <imgui_impl_glfw.h>
#include <imgui_impl_opengl3.h>

namespace steammock
{
namespace
{

using steammock::FriendSnapshot;
using steammock::OverlayState;
using steammock::SessionSnapshot;

// Each overlay carries its own ImGui context, because one context cannot drive
// two platform windows without the docking branch's viewports - which this tree's
// ImGui does not carry. The window's user pointer is the context, so a callback
// that arrives on one overlay can make that overlay current before the backend
// sees the event; without that, a click on the second overlay would be delivered
// to the first one's input state.
ImGuiContext* context_of(GLFWwindow* window)
{
    return static_cast<ImGuiContext*>(glfwGetWindowUserPointer(window));
}

void overlay_mouse_button(GLFWwindow* window, int button, int action, int mods)
{
    ImGui::SetCurrentContext(context_of(window));
    ImGui_ImplGlfw_MouseButtonCallback(window, button, action, mods);
}

void overlay_cursor_pos(GLFWwindow* window, double x, double y)
{
    ImGui::SetCurrentContext(context_of(window));
    ImGui_ImplGlfw_CursorPosCallback(window, x, y);
}

void overlay_scroll(GLFWwindow* window, double x, double y)
{
    ImGui::SetCurrentContext(context_of(window));
    ImGui_ImplGlfw_ScrollCallback(window, x, y);
}

void overlay_cursor_enter(GLFWwindow* window, int entered)
{
    ImGui::SetCurrentContext(context_of(window));
    ImGui_ImplGlfw_CursorEnterCallback(window, entered);
}

// The largest visible, unowned top-level window of a process: the game's own
// frame rather than a tool window or one of the console's. Null when the process
// has no window yet, which is a session that connected before it drew.
struct WindowSearch
{
    DWORD pid = 0;
    HWND best = nullptr;
    LONG area = -1;
};

BOOL CALLBACK find_window_proc(HWND window, LPARAM param)
{
    // EnumWindows hands back the pointer it was given as LPARAM, so this is the
    // API's cast rather than a shortcut around a type.
    auto* search =
        reinterpret_cast<WindowSearch*>(param); // NOLINT(performance-no-int-to-ptr)
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid != search->pid || !IsWindowVisible(window) || GetWindow(window, GW_OWNER) != nullptr)
    {
        return TRUE;
    }
    RECT rect{};
    if (!GetClientRect(window, &rect))
    {
        return TRUE;
    }
    const LONG area = (rect.right - rect.left) * (rect.bottom - rect.top);
    if (area > search->area)
    {
        search->best = window;
        search->area = area;
    }
    return TRUE;
}

HWND window_of_process(std::int64_t pid)
{
    WindowSearch search;
    search.pid = static_cast<DWORD>(pid);
    EnumWindows(&find_window_proc, reinterpret_cast<LPARAM>(&search));
    return search.best;
}

const SessionSnapshot* find_game(const std::vector<SessionSnapshot>& games,
                                 const std::string& session)
{
    for (const SessionSnapshot& game : games)
    {
        if (game.id == session)
        {
            return &game;
        }
    }
    return nullptr;
}

void draw_friends(const SessionSnapshot& game, Server& server, std::string& note)
{
    const OverlayState& overlay = game.overlay;
    if (overlay.lobby != 0)
    {
        ImGui::Text("Inviting into lobby %llu", static_cast<unsigned long long>(overlay.lobby));
    }
    else if (!overlay.connect_string.empty())
    {
        ImGui::Text("Inviting into %s", overlay.connect_string.c_str());
    }
    else
    {
        ImGui::TextDisabled("The friends list. No lobby was named to invite into.");
    }
    ImGui::Separator();
    if (game.friends.empty())
    {
        ImGui::TextDisabled("This profile has no friends.");
        return;
    }
    const ImGuiTableFlags flags =
        ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("overlay_friends", 3, flags))
    {
        ImGui::TableSetupColumn("friend");
        ImGui::TableSetupColumn("identity");
        ImGui::TableSetupColumn("");
        ImGui::TableHeadersRow();
        for (const FriendSnapshot& friend_entry : game.friends)
        {
            ImGui::PushID(static_cast<int>(friend_entry.steam_id));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(friend_entry.persona_name.c_str());
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", friend_entry.profile.empty() ? "not in this run"
                                                                   : friend_entry.profile.c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(friend_entry.in_lobby || overlay.lobby == 0);
            if (ImGui::Button(friend_entry.in_lobby ? "in lobby" : "Invite"))
            {
                note = server.invite_from_overlay(game.id, friend_entry.steam_id)
                           ? "invited " + friend_entry.persona_name
                           : "could not invite " + friend_entry.persona_name;
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
}

void draw_achievements(const SessionSnapshot& game)
{
    if (game.achievements.empty())
    {
        ImGui::TextDisabled("This profile has no achievements.");
        return;
    }
    for (const Achievement& achievement : game.achievements)
    {
        ImGui::Text("%s %s", achievement.achieved ? "[x]" : "[ ]", achievement.name.c_str());
        if (!achievement.display_description.empty())
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", achievement.display_description.c_str());
        }
    }
}

void draw_stats(const SessionSnapshot& game)
{
    if (game.stats.empty())
    {
        ImGui::TextDisabled("This profile has no stats.");
        return;
    }
    if (ImGui::BeginTable("overlay_stats", 2, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg))
    {
        ImGui::TableSetupColumn("stat");
        ImGui::TableSetupColumn("value");
        ImGui::TableHeadersRow();
        for (const auto& [name, value] : game.stats)
        {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(name.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%lld", static_cast<long long>(value));
        }
        ImGui::EndTable();
    }
}

void draw_page(const OverlayState& overlay)
{
    if (!overlay.url.empty())
    {
        ImGui::TextUnformatted("Web page");
        ImGui::TextWrapped("%s", overlay.url.c_str());
    }
    if (overlay.store_app != 0)
    {
        ImGui::Text("Store page for app %u", static_cast<unsigned>(overlay.store_app));
    }
    if (!overlay.connect_string.empty())
    {
        ImGui::TextUnformatted("Connect string");
        ImGui::TextWrapped("%s", overlay.connect_string.c_str());
    }
    if (overlay.user != 0)
    {
        ImGui::Text("User %llu", static_cast<unsigned long long>(overlay.user));
    }
}

void draw_settings(const OverlayState& overlay)
{
    const char* positions[] = {"top-left", "top-right", "bottom-left", "bottom-right"};
    const std::int32_t position = overlay.notification_position;
    ImGui::Text("Notifications: %s",
                position >= 0 && position <= 3 ? positions[position] : "unknown");
    ImGui::Text("Inset: %d x %d", overlay.inset_horizontal, overlay.inset_vertical);
    ImGui::Text("Overlay enabled: %s", overlay.enabled ? "yes" : "no");
    if (!overlay.protocols.empty())
    {
        ImGui::TextUnformatted("Protocols");
        for (const std::string& protocol : overlay.protocols)
        {
            ImGui::BulletText("%s", protocol.c_str());
        }
    }
}

// The page, drawn into a window that is already the size of the game's client
// area: the whole window is the overlay, and the dark fill is what dims the game
// behind it, the way Steam does.
void draw_overlay(const SessionSnapshot& game, Server& server, std::string& note)
{
    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->WorkPos);
    ImGui::SetNextWindowSize(viewport->WorkSize);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.05f, 0.07f, 0.90f));
    const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                   ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse |
                                   ImGuiWindowFlags_NoScrollbar |
                                   ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin("##steam_overlay", nullptr, flags))
    {
        const OverlayState& overlay = game.overlay;
        ImGui::TextUnformatted("STEAM");
        ImGui::SameLine();
        ImGui::TextDisabled("overlay  //  %s  //  %s", game.exe.c_str(), game.profile.c_str());
        ImGui::SameLine(std::max(ImGui::GetContentRegionMax().x - 90.0f, 0.0f));
        if (ImGui::Button("Close"))
        {
            server.set_overlay_active(game.id, false, true);
        }
        if (!note.empty())
        {
            ImGui::TextWrapped("%s", note.c_str());
        }
        ImGui::Separator();

        const std::string& dialog = overlay.dialog;
        const bool page = !overlay.url.empty() || overlay.store_app != 0 ||
                          !overlay.connect_string.empty() || overlay.user != 0;
        if (ImGui::BeginTabBar("overlay_tabs"))
        {
            const ImGuiTabItemFlags friends_selected =
                dialog == "invite" || dialog == "friends" ? ImGuiTabItemFlags_SetSelected : 0;
            if (ImGui::BeginTabItem("Friends", nullptr, friends_selected))
            {
                draw_friends(game, server, note);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Achievements"))
            {
                draw_achievements(game);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Stats"))
            {
                draw_stats(game);
                ImGui::EndTabItem();
            }
            if (page && ImGui::BeginTabItem("Page", nullptr, ImGuiTabItemFlags_SetSelected))
            {
                draw_page(overlay);
                ImGui::EndTabItem();
            }
            if (ImGui::BeginTabItem("Settings", nullptr,
                                    dialog == "settings" ? ImGuiTabItemFlags_SetSelected : 0))
            {
                draw_settings(overlay);
                ImGui::EndTabItem();
            }
            ImGui::EndTabBar();
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

} // namespace

struct OverlayWindows::Entry
{
    std::string session;
    GLFWwindow* window = nullptr;
    ImGuiContext* context = nullptr;
    HWND game_window = nullptr;
    std::string note;
    bool visible = false;
};

OverlayWindows::OverlayWindows() = default;

OverlayWindows::~OverlayWindows()
{
    clear();
}

void OverlayWindows::open_window(Entry& entry, const SessionSnapshot& game)
{
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    glfwWindowHint(GLFW_FLOATING, GLFW_TRUE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
    glfwWindowHint(GLFW_TRANSPARENT_FRAMEBUFFER, GLFW_TRUE);
    entry.window = glfwCreateWindow(640, 480, "Steam overlay", nullptr, nullptr);
    if (entry.window == nullptr)
    {
        return;
    }
    glfwMakeContextCurrent(entry.window);
    entry.context = ImGui::CreateContext();
    ImGui::SetCurrentContext(entry.context);
    ImGui::StyleColorsDark();
    ImGui::GetIO().IniFilename = nullptr;
    ImGui_ImplGlfw_InitForOpenGL(entry.window, false);
    ImGui_ImplOpenGL3_Init("#version 330");

    glfwSetWindowUserPointer(entry.window, entry.context);
    glfwSetMouseButtonCallback(entry.window, &overlay_mouse_button);
    glfwSetCursorPosCallback(entry.window, &overlay_cursor_pos);
    glfwSetScrollCallback(entry.window, &overlay_scroll);
    glfwSetCursorEnterCallback(entry.window, &overlay_cursor_enter);

    // Always on top, never activated: an overlay that takes focus from the game
    // would be an overlay the game stops updating behind - Spacewar drops every
    // key on a frame where its window is not the foreground one. WS_EX_NOACTIVATE
    // keeps the game's claim to the front while the mouse still reaches this.
    const HWND native = glfwGetWin32Window(entry.window);
    const LONG_PTR extended = GetWindowLongPtrW(native, GWL_EXSTYLE);
    SetWindowLongPtrW(native, GWL_EXSTYLE,
                      extended | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST);
    SetWindowPos(native, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    entry.session = game.id;
}

void OverlayWindows::close_window(Entry& entry)
{
    if (entry.window == nullptr)
    {
        return;
    }
    glfwMakeContextCurrent(entry.window);
    ImGui::SetCurrentContext(entry.context);
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext(entry.context);
    entry.context = nullptr;
    glfwDestroyWindow(entry.window);
    entry.window = nullptr;
}

void OverlayWindows::place(Entry& entry, const SessionSnapshot& game)
{
    bool visible = false;
    if (entry.game_window != nullptr)
    {
        RECT rect{};
        POINT origin{0, 0};
        if (GetClientRect(entry.game_window, &rect) && ClientToScreen(entry.game_window, &origin))
        {
            const int width = std::max<int>(rect.right - rect.left, 320);
            const int height = std::max<int>(rect.bottom - rect.top, 240);
            glfwSetWindowPos(entry.window, origin.x, origin.y);
            glfwSetWindowSize(entry.window, width, height);
        }
        // The overlay is part of the game's frame as far as the reader is
        // concerned, so it is up whenever that frame is: two clients side by side
        // each keep their own overlay, which is the point of one window per game.
        visible = IsWindowVisible(entry.game_window) && !IsIconic(entry.game_window);
    }
    else
    {
        // A session with no window yet - a probe, or a game before it draws. Put
        // the overlay in the middle of the primary display so it is still usable.
        int area_x = 0;
        int area_y = 0;
        int area_w = 0;
        int area_h = 0;
        if (GLFWmonitor* monitor = glfwGetPrimaryMonitor())
        {
            glfwGetMonitorWorkarea(monitor, &area_x, &area_y, &area_w, &area_h);
        }
        if (area_w > 0 && area_h > 0)
        {
            const int width = std::min(area_w, 900);
            const int height = std::min(area_h, 640);
            glfwSetWindowPos(entry.window, area_x + (area_w - width) / 2,
                             area_y + (area_h - height) / 2);
            glfwSetWindowSize(entry.window, width, height);
        }
        visible = true;
    }
    if (visible != entry.visible)
    {
        if (visible)
        {
            glfwShowWindow(entry.window);
        }
        else
        {
            glfwHideWindow(entry.window);
        }
        entry.visible = visible;
    }
}

void OverlayWindows::sync(const std::vector<SessionSnapshot>& games)
{
    GLFWwindow* previous_window = glfwGetCurrentContext();
    ImGuiContext* previous_context = ImGui::GetCurrentContext();

    for (auto entry = _entries.begin(); entry != _entries.end();)
    {
        const SessionSnapshot* game = find_game(games, (*entry)->session);
        if (game == nullptr || !game->overlay.active)
        {
            close_window(**entry);
            entry = _entries.erase(entry);
        }
        else
        {
            ++entry;
        }
    }

    for (const SessionSnapshot& game : games)
    {
        if (!game.overlay.active)
        {
            continue;
        }
        Entry* entry = nullptr;
        for (const std::unique_ptr<Entry>& existing : _entries)
        {
            if (existing->session == game.id)
            {
                entry = existing.get();
                break;
            }
        }
        if (entry == nullptr)
        {
            auto created = std::make_unique<Entry>();
            open_window(*created, game);
            if (created->window == nullptr)
            {
                continue;
            }
            entry = created.get();
            _entries.push_back(std::move(created));
        }
        entry->game_window = window_of_process(game.pid);
        place(*entry, game);
    }

    if (previous_window != nullptr)
    {
        glfwMakeContextCurrent(previous_window);
    }
    ImGui::SetCurrentContext(previous_context);
}

void OverlayWindows::render(Server& server, const std::vector<SessionSnapshot>& games)
{
    GLFWwindow* previous_window = glfwGetCurrentContext();
    ImGuiContext* previous_context = ImGui::GetCurrentContext();

    for (const std::unique_ptr<Entry>& entry : _entries)
    {
        if (entry->window == nullptr || !entry->visible)
        {
            continue;
        }
        const SessionSnapshot* game = find_game(games, entry->session);
        if (game == nullptr)
        {
            continue;
        }
        glfwMakeContextCurrent(entry->window);
        ImGui::SetCurrentContext(entry->context);
        ImGui_ImplOpenGL3_NewFrame();
        ImGui_ImplGlfw_NewFrame();
        ImGui::NewFrame();
        draw_overlay(*game, server, entry->note);
        ImGui::Render();

        int width = 0;
        int height = 0;
        glfwGetFramebufferSize(entry->window, &width, &height);
        glViewport(0, 0, width, height);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
        glfwSwapBuffers(entry->window);
    }

    if (previous_window != nullptr)
    {
        glfwMakeContextCurrent(previous_window);
    }
    ImGui::SetCurrentContext(previous_context);
}

bool OverlayWindows::toggle_foreground(Server& server,
                                       const std::vector<SessionSnapshot>& games) const
{
    const HWND foreground = GetForegroundWindow();
    DWORD pid = 0;
    if (foreground != nullptr)
    {
        GetWindowThreadProcessId(foreground, &pid);
    }
    for (const SessionSnapshot& game : games)
    {
        if (game.pid != static_cast<std::int64_t>(pid))
        {
            continue;
        }
        if (game.overlay.active)
        {
            server.set_overlay_active(game.id, false, true);
        }
        else
        {
            server.open_overlay(game.id, "friends");
        }
        return true;
    }
    return false;
}

void OverlayWindows::clear()
{
    for (const std::unique_ptr<Entry>& entry : _entries)
    {
        close_window(*entry);
    }
    _entries.clear();
}

} // namespace steammock
