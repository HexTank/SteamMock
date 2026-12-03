#pragma once

#include <memory>
#include <string>
#include <vector>

#include "bridge/server.hpp"

struct GLFWwindow;

namespace steammock
{

// ---------------------------------------------------------------------------
//  One overlay window per game.
// ---------------------------------------------------------------------------
//  Real Steam draws the overlay inside the game's own window because it is
//  injected into the process. A replacement steam_api.dll cannot be, so this is
//  the next best thing: a borderless, always-on-top window placed over the game
//  it belongs to, following that game's client area and hiding when the game is
//  not the window in front. Two clients open two overlays, each over its own
//  game, and Shift+Tab acts on the one with focus - which is what makes a run of
//  several games readable rather than one overlay shared by all of them.
//
//  It is the live view that owns these, because it is the only process with a
//  GL context and the run's snapshots; nothing here answers a game's call.
class OverlayWindows
{
  public:
    OverlayWindows();
    ~OverlayWindows();

    OverlayWindows(const OverlayWindows&) = delete;
    OverlayWindows& operator=(const OverlayWindows&) = delete;

    // Creates, moves, shows and destroys windows so that exactly the games whose
    // overlay is open have one. Cheap when nothing changed.
    void sync(const std::vector<SessionSnapshot>& games);

    // Draws each open overlay into its own window and presents it. The caller's
    // GL and ImGui context are restored before this returns.
    void render(Server& server, const std::vector<SessionSnapshot>& games);

    // Shift+Tab: the game whose window has focus, which is the one Steam would
    // act on. False when no game has it, which is the same nothing Steam gives.
    bool toggle_foreground(Server& server, const std::vector<SessionSnapshot>& games) const;

    // Destroys every window and its ImGui context. Called before glfwTerminate,
    // because a window outliving its GLFW is a window that cannot be destroyed.
    void clear();

  private:
    struct Entry;

    void open_window(Entry& entry, const SessionSnapshot& game);
    void close_window(Entry& entry);
    void place(Entry& entry, const SessionSnapshot& game);

    std::vector<std::unique_ptr<Entry>> _entries;
};

} // namespace steammock
