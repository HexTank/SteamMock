#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bridge/json_read.hpp"
#include "bridge/session.hpp"

namespace steammock
{

// ---------------------------------------------------------------------------
//  The lobbies this run has, and who is in them.
// ---------------------------------------------------------------------------
//  A lobby is the one thing a single game cannot have on its own: "find the one
//  somebody else made" is the entire point of one, and nothing held inside a
//  session can answer it. So this is the only backend state that is not per game.
//  It outlives a session - a game that disconnects stays in its lobby until it
//  leaves - and it is what makes two instances agree about the same room instead
//  of each being handed a convenient story.
//
//  It answers only from what games have actually done. A lobby it has not seen,
//  or a call it does not know, is declined, so the scenario and the session still
//  get their say in that order: a scenario that wants to lie about a lobby goes on
//  winning, because the world only speaks about rooms that exist.

struct LobbyMember
{
    std::uint64_t steam_id = 0;
    std::string persona;
    std::vector<std::pair<std::string, std::string>> data;

    const std::string* find(const std::string& key) const noexcept;
    void set(std::string key, std::string value);
};

struct Lobby
{
    std::uint64_t id = 0;
    std::uint64_t owner = 0;
    std::int64_t max_members = 4;
    std::vector<std::pair<std::string, std::string>> data;
    std::vector<LobbyMember> members;

    // What the room says about its game server, which is how a game that has one lets
    // the others find it - and, for a client, the only thing needed to connect. Steam
    // hands the address over in host order and does not interpret it, and neither does
    // this: it is the game's to make sense of.
    bool has_game_server = false;
    std::uint32_t game_server_ip = 0;
    std::uint16_t game_server_port = 0;
    std::uint64_t game_server_id = 0;

    LobbyMember* find_member(std::uint64_t steam_id) noexcept;
    const LobbyMember* find_member(std::uint64_t steam_id) const noexcept;
    const std::string* find_data(const std::string& key) const noexcept;
    void set_data(std::string key, std::string value);
};

// What one game sent another over Steam's own network: the bytes, the channel they belong
// to, and who sent them - which is what a reader is told beside the payload.
struct P2PPacket
{
    std::uint64_t remote = 0;
    std::int32_t channel = 0;
    std::string bytes;
    // Whether the two ends are in one process. A packet a session sends to one of its own
    // ends never leaves the machine, so it is already here when that end next reads, and
    // the read serves it before anything that came over the wire. It matters because a
    // session that hosts is a server and a client at once: the owner's own ticket reaches
    // its own game server by a round trip inside one process, while a guest's comes from
    // another machine - and a game that acts on the roster before its own update lands is
    // a game in the wrong slot. Real Steam has that asymmetry whether it says so or not.
    bool loopback = false;
};

// An invitation somebody has been sent and has not answered yet. It is the invitation
// the live view and the target game's overlay draw, and it holds the inviter's name
// because the target may outlive the room that named them.
struct PendingInvite
{
    std::uint64_t inviter = 0;
    std::string inviter_name;
    std::uint64_t lobby = 0;
};

// What one lobby call resolved to, plus what the *other* members have to be told.
//
// A notification names a Steam id rather than a session because only the server
// knows which connection belongs to which identity, and only the server knows who
// is still connected to hear it.
class LobbyWorld
{
  public:
    // A lobby id the way Steam hands them out: the lobby type and universe in the
    // top bits, so a game is passed something that looks like a CSteamID rather
    // than a small counter it might mistake for an index.
    static constexpr std::uint64_t kFirstLobbyId = 109775240917155840ull;

    // The endpoint a test invitation names. Nothing is behind it and nothing is expected to
    // be: it sits below the first room this run can mint, so it can never name a room a game
    // made, and the target is not expected to join it. It is for the card and the accept UI.
    static constexpr std::uint64_t kTestInviteLobby = kFirstLobbyId - 1ull;

    // Call handles are ours to choose - a game only ever hands one back - but they
    // must not collide within a run, because that is what a call result is filed
    // under.
    static constexpr std::uint64_t kFirstCallHandle = 1000;

    // The first game server's Steam id: the account type in the top bits says "anonymous
    // game server", which is what tells a server apart from the players in its room.
    //
    // The universe has to be a real one as well, and that is not decoration: a game
    // deciding whether the address a lobby published is worth connecting to asks
    // CSteamID::IsValid(), which refuses an invalid universe before it looks at
    // anything else. Spacewar's client is exactly that game - it receives the lobby's
    // game server, asks IsValid(), and quietly does nothing when the answer is no,
    // which is a client that never connects and says nothing about why.
    //
    // The two names below are the SDK's k_EUniversePublic and
    // k_EAccountTypeAnonGameServer written out: this tree carries no Valve
    // enumeration, so the values say what they are here instead.
    static constexpr std::uint64_t kUniversePublic = 1;
    static constexpr std::uint64_t kAnonymousGameServer = 4;
    static constexpr std::uint64_t kFirstGameServerId =
        (kUniversePublic << 56) | (kAnonymousGameServer << 52) | 1ull;

    // The user handles the two ends of a process answer under. Steam runs a game
    // server as a user of its own on the same pipe as the customer it sits beside, and
    // a game asks for an interface under the handle it means. That is the only thing
    // that tells a customer's ISteamNetworking from a game server's: both are handed
    // the same version string and both then make the same calls. The world is where
    // those handles are given out, so it is also where a call can be read back to the
    // end that made it.
    static constexpr std::int32_t kCustomerHSteamUser = 1;
    static constexpr std::int32_t kGameServerHSteamUser = 2;

    // The calls this world answers, so a test can prove every one of them is a
    // name the stub can actually send.
    static std::vector<std::string> handled_calls();

    // What one lobby call resolved to.
    //
    // False means "this world has nothing to say about it", and it covers two cases a
    // caller cannot tell apart: a call that is not a lobby call at all, and one that is
    // - for a room this run has never seen, or a room with no game server yet. Both are
    // the same answer to the same question ("does the world have an opinion?"), and the
    // scenario and the session then get their say, which is the order the harness
    // promises. A caller that ever needs the difference has to ask for it explicitly.
    bool answer(const Session& session, const std::string& call, const Json& args, Answer& out,
                std::vector<std::pair<std::uint64_t, Json>>& notifications);

    // Sends one invite. The overlay's friend picker and InviteUserToLobby both come through
    // here, so the two cannot drift, and so does the live view's own invite control. The
    // invitation waits in this world until the target accepts or declines it. False when
    // the room is not one this game is in, the target is not a friend, or the target is
    // already standing in the room - which is Steam declining the same three things.
    bool invite_friend(const Session& session, std::uint64_t lobby_id, std::uint64_t invitee,
                       std::vector<std::pair<std::uint64_t, Json>>& notifications);

    // An invitation a run makes to itself, for testing the target's side without a second
    // client to send one. It names kTestInviteLobby rather than a room: no room is made and
    // none is expected to be joined, because the card and the game's own accept path are
    // what is being tried. False when the two are the same identity.
    bool send_test_invite(std::uint64_t invitee, std::uint64_t inviter,
                          const std::string& inviter_name, std::int64_t app_id,
                          std::vector<std::pair<std::uint64_t, Json>>& notifications);

    // A member a test adds to, removes from or kicks out of a room, as if a second client
    // had done it. The room is one this run already has, because a roster with nobody in
    // it is not what the live view is trying. False when the room or member is not there,
    // or the change is a no-op.
    bool test_member_join(std::uint64_t lobby_id, std::uint64_t member_id,
                          const std::string& persona,
                          std::vector<std::pair<std::uint64_t, Json>>& notifications);
    bool test_member_leave(std::uint64_t lobby_id, std::uint64_t member_id,
                           std::vector<std::pair<std::uint64_t, Json>>& notifications);
    bool test_member_kick(std::uint64_t lobby_id, std::uint64_t member_id,
                          std::uint64_t admin_id,
                          std::vector<std::pair<std::uint64_t, Json>>& notifications);

    // The invitations waiting on one identity, newest last. Empty when there are none,
    // which is what a live view draws no prompt for.
    std::vector<PendingInvite> invites_for(std::uint64_t steam_id) const;

    // The target's answer. Accepting removes the invitation and queues the join request
    // a real client sends when the person clicks the toast; the game reads it on its next
    // call and joins through its own parser. Declining removes it and tells nobody.
    bool accept_invite(std::uint64_t invitee, std::uint64_t lobby,
                       std::vector<std::pair<std::uint64_t, Json>>& notifications);
    bool decline_invite(std::uint64_t invitee, std::uint64_t lobby);

    // The first room this identity is standing in, or 0 when it is in none. The live view
    // invites from its game's current room rather than from an overlay dialog's named one.
    std::uint64_t lobby_of(std::uint64_t steam_id) const noexcept;

    // A session has gone without calling LeaveLobby. Every room it was in loses it, the
    // room is told with a disconnect transition, and ownership moves if it held any.
    bool session_disconnected(std::uint64_t steam_id,
                              std::vector<std::pair<std::uint64_t, Json>>& notifications);

    // The room behind an id, for a viewer that needs to draw it - the live view's
    // overlay, which asks whether a friend already has a seat before offering to send
    // an invite. Null for a room this run has never seen.
    const Lobby* find_lobby(std::uint64_t id) const noexcept;

  private:
    Lobby* find_lobby(std::uint64_t id) noexcept;
    const LobbyMember* find_member_anywhere(std::uint64_t steam_id) const noexcept;

    // Removes one member and keeps the room's owner pointing at somebody still in it.
    // Every leave, kick and disconnect goes through here, so the invariant lives once.
    bool erase_member(Lobby& lobby, std::uint64_t member_id);

    // A room nobody is in is not a room a browser should find. It is removed with any
    // invitations that still name it, after the removal that emptied it has been
    // announced to whoever was left to hear it.
    void prune_empty_lobbies();

    // Files the card a target's overlay draws, replacing one it already has for the same
    // room rather than stacking a second prompt.
    void queue_invite(std::uint64_t invitee, PendingInvite invite);

    // The name this run knows for a player, whoever they are and whether or not they are
    // still in a room. Empty means this run has never heard from them.
    std::string player_name(std::uint64_t steam_id) const;

    // Learn a player's name, once. The first name a run hears for an id is the one it keeps,
    // which is what makes a name stable across the comings and goings of a room.
    void remember_player(std::uint64_t steam_id, const std::string& persona);

    // What a member joining or leaving means for everyone else in the room.
    void notify_member_change(const Lobby& lobby, const LobbyMember& member,
                              std::uint64_t making_change, std::uint32_t state_change,
                              std::vector<std::pair<std::uint64_t, Json>>& notifications) const;

    // The identity this session answers to as a game server: minted the first time it is
    // asked for, and found rather than minted when a packet is being routed.
    std::uint64_t game_server_id_of(std::uint64_t user);
    std::uint64_t known_game_server_id(std::uint64_t user) const noexcept;

    // One game's packets, by the Steam id they were addressed to. A session that hosts
    // is a customer and a game server at once and has an id for each, and a packet
    // addressed to either of them is for this process - but not for both of its ends,
    // which is why every read says which handle it was made through. A packet whose ends
    // are the same process is marked at the send, and a read serves it first.
    void queue_packet(std::uint64_t to, std::uint64_t from, std::int32_t channel,
                      const std::string& bytes, bool loopback);

    // Where the packet a read would take is, as two positions rather than a pointer:
    // which queue, and where in it. Computed in one place so that a read and the drop
    // that follows it cannot choose different packets - which is what erasing by
    // address used to stand for, and what a queue that reallocated would have broken.
    struct PacketPosition
    {
        bool found = false;
        std::size_t queue = 0; // which entry of `_packets`
        std::size_t index = 0; // where in that entry's own vector
    };
    PacketPosition locate_packet(std::uint64_t user, std::int32_t hSteamUser,
                                 std::int32_t channel) const noexcept;

    // The packet a read would hand over - the first on this end and channel, except
    // that one whose ends are the same process comes first - or null when there is none.
    const P2PPacket* peek_packet(std::uint64_t user, std::int32_t hSteamUser,
                                 std::int32_t channel) const noexcept;
    void drop_packet(std::uint64_t user, std::int32_t hSteamUser, std::int32_t channel);

    // The end a call made through this user handle belongs to: the game server this world
    // minted for the session when the handle is a game server's, and the session's own id
    // otherwise - which is what a process without one of those is. A read finds the queue
    // this names and a send is stamped with it, because it is the same end either way.
    std::uint64_t endpoint_of(std::uint64_t user, std::int32_t hSteamUser) const noexcept;

    // The session behind a Steam id, which is the id itself unless it names a game server,
    // and whether this pair has already talked - the question Steam's session request hangs
    // on. `first_contact` is the whole of that question *and* the answer to it: asking it
    // is what records that they now have, so it is named for what it does rather than for
    // what it looks like.
    std::uint64_t user_of(std::uint64_t id) const noexcept;
    bool first_contact(std::uint64_t from, std::uint64_t to);

    std::vector<Lobby> _lobbies;
    std::uint64_t _next_lobby_id = kFirstLobbyId;
    std::uint64_t _next_call = kFirstCallHandle;

    // Invitations sent and not answered, by invitee. One per room: a second invitation
    // into the room a person already has a card for replaces it rather than stacking a
    // duplicate prompt on the same target.
    std::vector<std::pair<std::uint64_t, PendingInvite>> _invites;

    // Every player this run has heard from, by Steam id, and the name they gave.
    //
    // This is here because a roster is asked for names by id, and the ids it asks about are
    // not only the people standing in a room: Spacewar draws its scoreboard - and the rows
    // of a leaderboard - from a fixed set of ids it collected as it played, and asks for
    // each name every time it rebuilds the list. Answering only for current members of a
    // room meant declining most of those, and a declined call is a game drawing an empty
    // name. A player who has left the room is still a player the run knows.
    //
    // Nothing here invents an identity: a name is learned from the profile of a session
    // that made a call, which is the identity the harness handed that process.
    std::vector<std::pair<std::uint64_t, std::string>> _players;

    // Where each session's game server says it would be, by Steam id. A game that starts
    // a server tells the SDK its game port and often passes zero for the address when it
    // publishes it, expecting Steam to fill both in - so the run has to know both to do
    // the same. Recorded from the calls that carry them, not asked for.
    std::vector<std::pair<std::uint64_t, std::uint16_t>> _game_ports;

    // The identity each session answers to as a game server. Minted the first time it asks,
    // which is what lets a packet addressed to a server be routed to the session running it
    // - and keeps two servers in one run from being handed the same id.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> _game_server_ids;

    // What one game has sent to another and the other has not read yet, by Steam id of the
    // recipient. Steam moves these itself and never shows them to anyone, so the only part
    // that has to be modelled is that they arrive whole and in the order they were sent.
    std::vector<std::pair<std::uint64_t, std::vector<P2PPacket>>> _packets;

    // Which pairs have talked, so a game is told the first time somebody it has not spoken
    // to writes to it - which is what Steam's session request is for.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> _contacts;
};

} // namespace steammock
