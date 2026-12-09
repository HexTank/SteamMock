#include "bridge/lobby.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "bridge/protocol.hpp"

namespace steammock
{

// ---------------------------------------------------------------------------
//  The rooms themselves.
// ---------------------------------------------------------------------------

const std::string* LobbyMember::find(const std::string& key) const noexcept
{
    for (const auto& [stored_key, stored_value] : data)
    {
        if (stored_key == key)
        {
            return &stored_value;
        }
    }
    return nullptr;
}

void LobbyMember::set(std::string key, std::string value)
{
    for (auto& [stored_key, stored_value] : data)
    {
        if (stored_key == key)
        {
            stored_value = std::move(value);
            return;
        }
    }
    data.emplace_back(std::move(key), std::move(value));
}

LobbyMember* Lobby::find_member(std::uint64_t steam_id) noexcept
{
    for (auto& member : members)
    {
        if (member.steam_id == steam_id)
        {
            return &member;
        }
    }
    return nullptr;
}

const LobbyMember* Lobby::find_member(std::uint64_t steam_id) const noexcept
{
    for (const auto& member : members)
    {
        if (member.steam_id == steam_id)
        {
            return &member;
        }
    }
    return nullptr;
}

const std::string* Lobby::find_data(const std::string& key) const noexcept
{
    for (const auto& [stored_key, stored_value] : data)
    {
        if (stored_key == key)
        {
            return &stored_value;
        }
    }
    return nullptr;
}

void Lobby::set_data(std::string key, std::string value)
{
    for (auto& [stored_key, stored_value] : data)
    {
        if (stored_key == key)
        {
            stored_value = std::move(value);
            return;
        }
    }
    data.emplace_back(std::move(key), std::move(value));
}

namespace
{

// --- the wire, read the way the state handlers read it ---------------------

std::uint64_t id_member(const Json& object, const char* key)
{
    const Json* value = json_member(object, key);
    if (value == nullptr || !value->is_number())
    {
        return 0;
    }
    return as_uint64(*value);
}

std::int64_t int_member(const Json& object, const char* key, std::int64_t fallback)
{
    const Json* value = json_member(object, key);
    if (value == nullptr || !value->is_number())
    {
        return fallback;
    }
    return as_int64(*value);
}

Json id_value(std::uint64_t id) { return Json(static_cast<std::int64_t>(id)); }

// --- answers ---------------------------------------------------------------

Answer answered(Json ret)
{
    Answer answer;
    answer.answered = true;
    answer.ret = std::move(ret);
    return answer;
}

// Everything the world answers is labelled "lobby", so a transcript says which
// calls came out of rooms games made rather than out of a scenario or a session.
constexpr const char* kLobbyVia = "lobby";

Answer from_lobby(Json ret)
{
    Answer answer = answered(std::move(ret));
    answer.via = kLobbyVia;
    return answer;
}

// An answer that also completes the call it came with. The stub has to know which
// call a payload belongs to, and that is the handle this answer returns - the same
// rule a scripted "then" entry follows, where the handle is filled in from the
// entry's own "ret".
Answer from_lobby_calling(Json ret, Json event)
{
    event["call"] = ret;
    Answer answer = answered(std::move(ret));
    answer.via = kLobbyVia;
    answer.events = Json::array();
    answer.events.push_back(std::move(event));
    return answer;
}

// How Steam tells a game that a friend wants it in a room: the friend, and a command line the
// game's own parser already understands. It is spelled exactly the way the rig launches a second
// instance with one, because it is the same parser on the other end.
Json game_join_request_payload(std::uint64_t friend_id, std::uint64_t lobby)
{
    Json fields = Json::object();
    fields["m_steamIDFriend"] = id_value(friend_id);
    fields["m_rgchConnect"] = Json("+connect_lobby " + std::to_string(lobby));

    Json event = Json::object();
    event["event"] = Json("GameRichPresenceJoinRequested_t");
    event["in"] = std::move(fields);
    return event;
}

// What a room's member sends a friend who is not in it. Steam's overlay is how a game normally
// invites, and this is the payload either way: what the friend is told is who asked and which
// room, and `m_ulGameID` is the game the room belongs to, which here is the app id - a CGameID
// for a room is a shape this harness does not mint, and no game in the SDK reads the field.
Json lobby_invite_payload(std::uint64_t inviter, std::uint64_t lobby, std::int64_t game)
{
    Json fields = Json::object();
    fields["m_ulSteamIDUser"] = id_value(inviter);
    fields["m_ulSteamIDLobby"] = id_value(lobby);
    fields["m_ulGameID"] = Json(static_cast<std::uint64_t>(game));

    Json event = Json::object();
    event["event"] = Json("LobbyInvite_t");
    event["in"] = std::move(fields);
    return event;
}

Json lobby_created_payload(std::uint64_t lobby)
{
    Json fields = Json::object();
    fields["m_eResult"] = Json(1); // k_EResultOK
    fields["m_ulSteamIDLobby"] = id_value(lobby);

    Json event = Json::object();
    event["event"] = Json("LobbyCreated_t");
    event["in"] = std::move(fields);
    return event;
}

Json lobby_match_list_payload(std::size_t count)
{
    Json fields = Json::object();
    fields["m_nLobbiesMatching"] = Json(static_cast<std::int64_t>(count));

    Json event = Json::object();
    event["event"] = Json("LobbyMatchList_t");
    event["in"] = std::move(fields);
    return event;
}

Json lobby_enter_payload(std::uint64_t lobby, std::int64_t response = 1)
{
    Json fields = Json::object();
    fields["m_ulSteamIDLobby"] = id_value(lobby);
    fields["m_rgfChatPermissions"] = Json(0);
    fields["m_bLocked"] = Json(false);
    fields["m_EChatRoomEnterResponse"] = Json(response);

    Json event = Json::object();
    event["event"] = Json("LobbyEnter_t");
    event["in"] = std::move(fields);
    return event;
}

// A room changed under somebody who did not ask. This one has no call to complete,
// so the stub delivers it to whoever registered a callback of its size - which is
// what the real SDK does with a callback nobody called.
Json chat_update_payload(std::uint64_t lobby, std::uint64_t who, std::uint64_t making_change,
                         std::uint32_t state_change)
{
    Json fields = Json::object();
    fields["m_ulSteamIDLobby"] = id_value(lobby);
    fields["m_ulSteamIDUserChanged"] = id_value(who);
    fields["m_ulSteamIDMakingChange"] = id_value(making_change);
    fields["m_rgfChatMemberStateChange"] = Json(static_cast<std::int64_t>(state_change));

    Json event = Json::object();
    event["event"] = Json("LobbyChatUpdate_t");
    event["in"] = std::move(fields);
    return event;
}

// "go and re-read this room": Steam sends both when a roster changes, and a game
// that only listens for one of them is a game that never notices. Spacewar listens
// for this one.
Json data_update_payload(std::uint64_t lobby, std::uint64_t member)
{
    Json fields = Json::object();
    fields["m_ulSteamIDLobby"] = id_value(lobby);
    fields["m_ulSteamIDMember"] = id_value(member);
    fields["m_bSuccess"] = Json(true);

    Json event = Json::object();
    event["event"] = Json("LobbyDataUpdate_t");
    event["in"] = std::move(fields);
    return event;
}

// "this room has a game server, and here it is": what the other members are told once
// one of them puts a server up, which is what a client connects to.
Json lobby_game_created_payload(const Lobby& lobby)
{
    Json fields = Json::object();
    fields["m_ulSteamIDLobby"] = id_value(lobby.id);
    fields["m_unIP"] = Json(static_cast<std::int64_t>(lobby.game_server_ip));
    fields["m_usPort"] = Json(static_cast<std::int64_t>(lobby.game_server_port));
    fields["m_ulSteamIDGameServer"] = id_value(lobby.game_server_id);

    Json event = Json::object();
    event["event"] = Json("LobbyGameCreated_t");
    event["in"] = std::move(fields);
    return event;
}

// EChatMemberStateChange
constexpr std::uint32_t kMemberEntered = 0x0001;
constexpr std::uint32_t kMemberLeft = 0x0002;
constexpr std::uint32_t kMemberDisconnected = 0x0004;
constexpr std::uint32_t kMemberKicked = 0x0008;

// What the target of a kick is told, beside the roster update the other members get.
Json lobby_kicked_payload(std::uint64_t lobby, std::uint64_t admin, bool due_to_disconnect)
{
    Json fields = Json::object();
    fields["m_ulSteamIDLobby"] = id_value(lobby);
    fields["m_ulSteamIDAdmin"] = id_value(admin);
    fields["m_bKickedDueToDisconnect"] = Json(due_to_disconnect);

    Json event = Json::object();
    event["event"] = Json("LobbyKicked_t");
    event["in"] = std::move(fields);
    return event;
}

// "somebody wants to talk to you": the callback a game answers by accepting the session,
// which is what a server does before it will serve whoever just knocked.
Json session_request_payload(std::uint64_t remote)
{
    Json fields = Json::object();
    fields["m_steamIDRemote"] = id_value(remote);

    Json event = Json::object();
    event["event"] = Json("P2PSessionRequest_t");
    event["in"] = std::move(fields);
    return event;
}

// The ticket a game is given, and the approval it is looked up by. Steam's own tickets are
// opaque blobs of a few hundred bytes that only Steam can read. What a game does with one
// here is check that it is not empty - Spacewar's client says "Looks like
// GetAuthSessionTicket didn't give us a good ticket" when the length comes back zero - and
// what a game server does is hand it back to be approved. So this is short, clearly fake
// and the same every run, and the approval below is "yes" for anyone who asks.
constexpr const char* kMockTicketHex = "6d6f636b2d7469636b65742d31"; // "mock-ticket-1"
// Counted from the literal rather than written down beside it, because it was written
// down beside it and said 14: whoever took the ticket copied a length that ran one byte
// past the data they were given. Two hex digits are one byte, so this cannot drift again.
constexpr std::int64_t kMockTicketBytes =
    static_cast<std::int64_t>((sizeof("6d6f636b2d7469636b65742d31") - 1u) / 2u);
constexpr std::int64_t kMockAuthTicketHandle = 1;

// The response a game server waits for between a client's connection attempt and letting it
// play: k_EAuthSessionResponseOK, which is 0, with the same player as the ticket's owner -
// which is what it is for a ticket nobody else's account issued.
constexpr std::int64_t kAuthSessionResponseOk = 0;

Json validate_auth_ticket_payload(std::uint64_t user, const char* side)
{
    Json fields = Json::object();
    fields["m_SteamID"] = id_value(user);
    fields["m_eAuthSessionResponse"] = Json(kAuthSessionResponseOk);
    fields["m_OwnerSteamID"] = id_value(user);

    Json event = Json::object();
    event["event"] = Json("ValidateAuthTicketResponse_t");
    // Which end asked for this. The two answers to the two BeginAuthSession calls carry the
    // same fields, so this is the only thing that says which one it is - and the end that
    // asked is the end whose callback object should hear it: see bridge/protocol.hpp.
    event["side"] = Json(side);
    event["in"] = std::move(fields);
    return event;
}

constexpr const char* kGetAuthSessionTicket = "SteamAPI_ISteamUser_GetAuthSessionTicket";
constexpr const char* kBeginAuthSession = "SteamAPI_ISteamGameServer_BeginAuthSession";
// The same question asked through the other interface: a game server asks it about a
// player, and a player asks it about the peer it is about to play with. Both are promised
// their answer as a ValidateAuthTicketResponse_t callback rather than as the return value,
// so a world that answers one of them and not the other leaves the side it skipped
// waiting for a validation that never comes.
constexpr const char* kUserBeginAuthSession = "SteamAPI_ISteamUser_BeginAuthSession";

constexpr const char* kCreateLobby = "SteamAPI_ISteamMatchmaking_CreateLobby";
constexpr const char* kRequestLobbyList = "SteamAPI_ISteamMatchmaking_RequestLobbyList";
constexpr const char* kGetLobbyByIndex = "SteamAPI_ISteamMatchmaking_GetLobbyByIndex";
constexpr const char* kJoinLobby = "SteamAPI_ISteamMatchmaking_JoinLobby";
constexpr const char* kLeaveLobby = "SteamAPI_ISteamMatchmaking_LeaveLobby";
constexpr const char* kGetNumLobbyMembers = "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers";
constexpr const char* kGetLobbyMemberByIndex = "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex";
constexpr const char* kGetLobbyOwner = "SteamAPI_ISteamMatchmaking_GetLobbyOwner";
constexpr const char* kGetLobbyData = "SteamAPI_ISteamMatchmaking_GetLobbyData";
constexpr const char* kSetLobbyData = "SteamAPI_ISteamMatchmaking_SetLobbyData";
constexpr const char* kGetLobbyDataCount = "SteamAPI_ISteamMatchmaking_GetLobbyDataCount";
constexpr const char* kGetLobbyMemberData = "SteamAPI_ISteamMatchmaking_GetLobbyMemberData";
constexpr const char* kSetLobbyMemberData = "SteamAPI_ISteamMatchmaking_SetLobbyMemberData";
constexpr const char* kGetLobbyMemberLimit = "SteamAPI_ISteamMatchmaking_GetLobbyMemberLimit";
constexpr const char* kSetLobbyMemberLimit = "SteamAPI_ISteamMatchmaking_SetLobbyMemberLimit";
constexpr const char* kSetLobbyJoinable = "SteamAPI_ISteamMatchmaking_SetLobbyJoinable";
constexpr const char* kSetLobbyType = "SteamAPI_ISteamMatchmaking_SetLobbyType";
constexpr const char* kRequestLobbyData = "SteamAPI_ISteamMatchmaking_RequestLobbyData";
constexpr const char* kSetLobbyGameServer = "SteamAPI_ISteamMatchmaking_SetLobbyGameServer";
constexpr const char* kGetLobbyGameServer = "SteamAPI_ISteamMatchmaking_GetLobbyGameServer";
constexpr const char* kGetFriendPersonaName = "SteamAPI_ISteamFriends_GetFriendPersonaName";
constexpr const char* kInviteUserToLobby = "SteamAPI_ISteamMatchmaking_InviteUserToLobby";
constexpr const char* kGameServerInit = "SteamInternal_GameServer_Init";
constexpr const char* kGameServerGetSteamID = "SteamAPI_ISteamGameServer_GetSteamID";
constexpr const char* kSendP2PPacket = "SteamAPI_ISteamNetworking_SendP2PPacket";
constexpr const char* kIsP2PPacketAvailable = "SteamAPI_ISteamNetworking_IsP2PPacketAvailable";
constexpr const char* kReadP2PPacket = "SteamAPI_ISteamNetworking_ReadP2PPacket";
constexpr const char* kAcceptP2PSession = "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser";
constexpr const char* kCloseP2PSession = "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser";

// The handle a process's game server answers under, which is what tells its
// ISteamNetworking from the customer's: one version string, one set of calls, and this
// as the only thing between them. The customer's handle is not here - a session already
// answers SteamAPI_GetHSteamUser, and the world is only where the second one comes from.
constexpr const char* kGameServerGetHSteamUser = "SteamGameServer_GetHSteamUser";
constexpr const char* kGameServerGetHSteamPipe = "SteamGameServer_GetHSteamPipe";

// 127.0.0.1 the way Steam hands addresses around: host order, so a game that reads it and
// passes it to inet_ntoa or htonl sees the machine it is standing on.
constexpr std::uint32_t kLoopback = 0x7F000001u;

} // namespace

// ---------------------------------------------------------------------------
//  Answering from the rooms.
// ---------------------------------------------------------------------------

std::vector<std::string> LobbyWorld::handled_calls()
{
    return {
        kCreateLobby,
        kRequestLobbyList,
        kGetLobbyByIndex,
        kJoinLobby,
        kLeaveLobby,
        kGetNumLobbyMembers,
        kGetLobbyMemberByIndex,
        kGetLobbyOwner,
        kGetLobbyData,
        kSetLobbyData,
        kGetLobbyDataCount,
        kGetLobbyMemberData,
        kSetLobbyMemberData,
        kGetLobbyMemberLimit,
        kSetLobbyMemberLimit,
        kSetLobbyJoinable,
        kSetLobbyType,
        kRequestLobbyData,
        kSetLobbyGameServer,
        kGetLobbyGameServer,
        kGetFriendPersonaName,
        kInviteUserToLobby,
        // Listened to without being answered - see answer() - and it belongs in this list
        // all the same: this is the surface a test proves the world knows, and a call the
        // world reads the port out of is one it handles.
        kGameServerInit,
        kGameServerGetSteamID,
        kSendP2PPacket,
        kIsP2PPacketAvailable,
        kReadP2PPacket,
        kAcceptP2PSession,
        kCloseP2PSession,
        kGameServerGetHSteamUser,
        kGameServerGetHSteamPipe,
        kGetAuthSessionTicket,
        kBeginAuthSession,
        kUserBeginAuthSession,
    };
}

Lobby* LobbyWorld::find_lobby(std::uint64_t id) noexcept
{
    for (auto& lobby : _lobbies)
    {
        if (lobby.id == id)
        {
            return &lobby;
        }
    }
    return nullptr;
}

const Lobby* LobbyWorld::find_lobby(std::uint64_t id) const noexcept
{
    for (const auto& lobby : _lobbies)
    {
        if (lobby.id == id)
        {
            return &lobby;
        }
    }
    return nullptr;
}

bool LobbyWorld::invite_friend(const Session& session, std::uint64_t lobby_id,
                               std::uint64_t invitee,
                               std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    // An invite comes from inside the room it is for: a game standing nowhere has no
    // room to name and no member to attribute the invite to.
    Lobby* lobby = find_lobby(lobby_id);
    const std::uint64_t me = session.profile().steam_id;
    if (lobby == nullptr || lobby->find_member(me) == nullptr)
    {
        return false;
    }
    // A friend is the only thing an invite can be sent to, which is Steam's own rule
    // and the one that gives the friends list a reason to exist.
    std::string friend_name;
    if (invitee == 0 || !session.profile().find_friend(invitee, friend_name))
    {
        return false;
    }
    if (lobby->find_member(invitee) != nullptr)
    {
        // Already in the room: there is nothing left to accept, and Steam treats an
        // invite to somebody standing there as one that went nowhere.
        return false;
    }
    notifications.emplace_back(invitee,
                               lobby_invite_payload(me, lobby->id, session.profile().app_id));
    // The invitation waits until the target answers it - the prompt is drawn over that
    // game, and the join request a real acceptance sends is queued from accept_invite().
    // A second invitation into the same room replaces the first: one room deserves one
    // card, not two.
    PendingInvite invite;
    invite.inviter = me;
    invite.inviter_name = session.profile().persona_name;
    invite.lobby = lobby->id;
    queue_invite(invitee, std::move(invite));
    return true;
}

bool LobbyWorld::send_test_invite(std::uint64_t invitee, std::uint64_t inviter,
                                  const std::string& inviter_name, std::int64_t app_id,
                                  std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    if (invitee == 0 || inviter == 0 || inviter == invitee)
    {
        return false;
    }
    // The endpoint is a dummy: the card and the game's own accept path are what the run is
    // trying, and nothing is expected to join a room behind it.
    notifications.emplace_back(invitee, lobby_invite_payload(inviter, kTestInviteLobby, app_id));
    PendingInvite invite;
    invite.inviter = inviter;
    invite.inviter_name = inviter_name;
    invite.lobby = kTestInviteLobby;
    queue_invite(invitee, std::move(invite));
    return true;
}

bool LobbyWorld::test_member_join(std::uint64_t lobby_id, std::uint64_t member_id,
                                  const std::string& persona,
                                  std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    Lobby* lobby = find_lobby(lobby_id);
    if (lobby == nullptr || member_id == 0 || lobby->find_member(member_id) != nullptr)
    {
        return false;
    }
    LobbyMember member;
    member.steam_id = member_id;
    member.persona = persona;
    member.set("name", persona);
    lobby->members.push_back(std::move(member));
    remember_player(member_id, persona);
    notify_member_change(*lobby, lobby->members.back(), member_id, kMemberEntered, notifications);
    return true;
}

bool LobbyWorld::test_member_leave(std::uint64_t lobby_id, std::uint64_t member_id,
                                   std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    Lobby* lobby = find_lobby(lobby_id);
    const LobbyMember* member = lobby != nullptr ? lobby->find_member(member_id) : nullptr;
    if (member == nullptr)
    {
        return false;
    }
    const LobbyMember leaving = *member;
    erase_member(*lobby, member_id);
    notify_member_change(*lobby, leaving, member_id, kMemberLeft, notifications);
    prune_empty_lobbies();
    return true;
}

bool LobbyWorld::test_member_kick(std::uint64_t lobby_id, std::uint64_t member_id,
                                  std::uint64_t admin_id,
                                  std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    Lobby* lobby = find_lobby(lobby_id);
    const LobbyMember* member = lobby != nullptr ? lobby->find_member(member_id) : nullptr;
    if (member == nullptr)
    {
        return false;
    }
    // The roster update goes to everyone still in the room, the target included; the
    // target also gets the callback that says it was a kick rather than a normal leave.
    const LobbyMember leaving = *member;
    notify_member_change(*lobby, leaving, admin_id, kMemberKicked, notifications);
    notifications.emplace_back(member_id, lobby_kicked_payload(lobby->id, admin_id, false));
    erase_member(*lobby, member_id);
    prune_empty_lobbies();
    return true;
}

void LobbyWorld::queue_invite(std::uint64_t invitee, PendingInvite invite)
{
    for (auto& [waiting_for, waiting] : _invites)
    {
        if (waiting_for == invitee && waiting.lobby == invite.lobby)
        {
            waiting = std::move(invite);
            return;
        }
    }
    _invites.emplace_back(invitee, std::move(invite));
}

std::vector<PendingInvite> LobbyWorld::invites_for(std::uint64_t steam_id) const
{
    std::vector<PendingInvite> invites;
    for (const auto& [waiting_for, invite] : _invites)
    {
        if (waiting_for == steam_id)
        {
            invites.push_back(invite);
        }
    }
    return invites;
}

bool LobbyWorld::accept_invite(std::uint64_t invitee, std::uint64_t lobby,
                               std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    for (auto it = _invites.begin(); it != _invites.end(); ++it)
    {
        if (it->first != invitee || it->second.lobby != lobby)
        {
            continue;
        }
        const PendingInvite invite = it->second;
        _invites.erase(it);
        // The room may have gone away while the invitation sat there. There is nothing
        // left to join, so accepting it tells the game nothing rather than inventing a
        // room to send it to - unless it names the test endpoint, where the dummy room is
        // the point and the join request is what exercises the game's own accept path.
        if (lobby != kTestInviteLobby && find_lobby(lobby) == nullptr)
        {
            return false;
        }
        notifications.emplace_back(invitee, game_join_request_payload(invite.inviter, lobby));
        return true;
    }
    return false;
}

bool LobbyWorld::decline_invite(std::uint64_t invitee, std::uint64_t lobby)
{
    for (auto it = _invites.begin(); it != _invites.end(); ++it)
    {
        if (it->first == invitee && it->second.lobby == lobby)
        {
            _invites.erase(it);
            return true;
        }
    }
    return false;
}

std::uint64_t LobbyWorld::lobby_of(std::uint64_t steam_id) const noexcept
{
    for (const Lobby& lobby : _lobbies)
    {
        if (lobby.find_member(steam_id) != nullptr)
        {
            return lobby.id;
        }
    }
    return 0;
}

bool LobbyWorld::session_disconnected(
    std::uint64_t steam_id, std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    bool removed = false;
    for (Lobby& lobby : _lobbies)
    {
        const LobbyMember* member = lobby.find_member(steam_id);
        if (member == nullptr)
        {
            continue;
        }
        const LobbyMember leaving = *member;
        erase_member(lobby, steam_id);
        notify_member_change(lobby, leaving, steam_id, kMemberDisconnected, notifications);
        removed = true;
    }
    prune_empty_lobbies();
    return removed;
}

const LobbyMember* LobbyWorld::find_member_anywhere(std::uint64_t steam_id) const noexcept
{
    for (const auto& lobby : _lobbies)
    {
        if (const LobbyMember* member = lobby.find_member(steam_id); member != nullptr)
        {
            return member;
        }
    }
    return nullptr;
}

std::string LobbyWorld::player_name(std::uint64_t steam_id) const
{
    for (const auto& player : _players)
    {
        if (player.first == steam_id)
        {
            return player.second;
        }
    }
    return std::string();
}

void LobbyWorld::remember_player(std::uint64_t steam_id, const std::string& persona)
{
    if (steam_id == 0 || persona.empty())
    {
        // An id of zero is not a player, and a name nobody gave is not a name: both would
        // be a row in a roster that answers a question with an answer nobody made.
        return;
    }
    for (auto& player : _players)
    {
        if (player.first == steam_id)
        {
            return;
        }
    }
    _players.emplace_back(steam_id, persona);
}

std::uint64_t LobbyWorld::known_game_server_id(std::uint64_t user) const noexcept
{
    for (const auto& [known_user, server_id] : _game_server_ids)
    {
        if (known_user == user)
        {
            return server_id;
        }
    }
    return 0;
}

std::uint64_t LobbyWorld::game_server_id_of(std::uint64_t user)
{
    const std::uint64_t known = known_game_server_id(user);
    if (known != 0)
    {
        return known;
    }
    // Minted on the first ask, so a second server in the same run cannot be handed the id
    // the first one is already known by.
    const std::uint64_t minted = kFirstGameServerId + _game_server_ids.size();
    _game_server_ids.emplace_back(user, minted);
    return minted;
}

std::uint64_t LobbyWorld::user_of(std::uint64_t id) const noexcept
{
    for (const auto& [known_user, server_id] : _game_server_ids)
    {
        if (server_id == id)
        {
            return known_user;
        }
    }
    return id;
}

bool LobbyWorld::first_contact(std::uint64_t from, std::uint64_t to)
{
    for (const auto& [peer_a, peer_b] : _contacts)
    {
        if (peer_a == from && peer_b == to)
        {
            return false; // this direction has already been announced
        }
        if (peer_a == to && peer_b == from)
        {
            return false; // they have talked, so Steam would not ask again
        }
    }
    _contacts.emplace_back(from, to);
    return true;
}

void LobbyWorld::queue_packet(std::uint64_t to, std::uint64_t from, std::int32_t channel,
                              const std::string& bytes, bool loopback)
{
    P2PPacket packet;
    packet.remote = from;
    packet.channel = channel;
    packet.bytes = bytes;
    packet.loopback = loopback;
    for (auto& [sent_to, queued] : _packets)
    {
        if (sent_to == to)
        {
            queued.push_back(std::move(packet));
            return;
        }
    }
    _packets.emplace_back(to, std::vector<P2PPacket>{std::move(packet)});
}

std::uint64_t LobbyWorld::endpoint_of(std::uint64_t user, std::int32_t hSteamUser) const noexcept
{
    // A session that hosts is a customer and a game server at once and has an id for
    // each, which are the two ends a packet can be waiting in and the two an id can
    // have been sent by. Which of them a call belongs to is the handle it was made
    // through, and that is the only thing that survives the trip: the two interfaces
    // answer to one name and neither takes a user.
    if (hSteamUser == kGameServerHSteamUser)
    {
        const std::uint64_t server = known_game_server_id(user);
        if (server != 0)
        {
            return server;
        }
    }
    // A handle this world never gave out, or none at all: the session's own end, which is
    // the one thing a process without a game server in it has.
    return user;
}

const P2PPacket* LobbyWorld::peek_packet(std::uint64_t user, std::int32_t hSteamUser,
                                         std::int32_t channel) const noexcept
{
    const PacketPosition at = locate_packet(user, hSteamUser, channel);
    return at.found ? &_packets[at.queue].second[at.index] : nullptr;
}

// Where the packet a read would take is: the first on this end and channel, with one
// exception - a packet whose ends are the same process never left the machine, so it is
// already here when the read happens rather than arriving behind anything else, and
// serving it first is what keeps a session's own exchange from queueing behind another
// game's.
LobbyWorld::PacketPosition LobbyWorld::locate_packet(std::uint64_t user, std::int32_t hSteamUser,
                                                     std::int32_t channel) const noexcept
{
    const std::uint64_t end = endpoint_of(user, hSteamUser);
    PacketPosition elsewhere;
    for (std::size_t queue = 0; queue < _packets.size(); ++queue)
    {
        if (_packets[queue].first != end)
        {
            continue;
        }
        const std::vector<P2PPacket>& packets = _packets[queue].second;
        for (std::size_t index = 0; index < packets.size(); ++index)
        {
            if (packets[index].channel != channel)
            {
                continue;
            }
            if (packets[index].loopback)
            {
                return PacketPosition{true, queue, index};
            }
            if (!elsewhere.found)
            {
                elsewhere = PacketPosition{true, queue, index};
            }
        }
    }
    return elsewhere;
}

void LobbyWorld::drop_packet(std::uint64_t user, std::int32_t hSteamUser, std::int32_t channel)
{
    // The packet a read would hand over, found the same way: a drop that picked a
    // different one would leave the game reading what it had already taken.
    const PacketPosition at = locate_packet(user, hSteamUser, channel);
    if (!at.found)
    {
        return;
    }
    std::vector<P2PPacket>& packets = _packets[at.queue].second;
    packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(at.index));
}

bool LobbyWorld::erase_member(Lobby& lobby, std::uint64_t member_id)
{
    for (std::size_t i = 0; i < lobby.members.size(); ++i)
    {
        if (lobby.members[i].steam_id != member_id)
        {
            continue;
        }
        lobby.members.erase(lobby.members.begin() + static_cast<std::ptrdiff_t>(i));
        if (lobby.owner == member_id)
        {
            // Steam hands the room to somebody still in it. With nobody left there is
            // no owner to name; the caller prunes the empty room after announcing it.
            lobby.owner = lobby.members.empty() ? 0 : lobby.members.front().steam_id;
        }
        return true;
    }
    return false;
}

void LobbyWorld::prune_empty_lobbies()
{
    for (auto lobby = _lobbies.begin(); lobby != _lobbies.end();)
    {
        if (!lobby->members.empty())
        {
            ++lobby;
            continue;
        }
        const std::uint64_t dead = lobby->id;
        _invites.erase(std::remove_if(_invites.begin(), _invites.end(),
                                      [dead](const std::pair<std::uint64_t, PendingInvite>& entry)
                                      { return entry.second.lobby == dead; }),
                       _invites.end());
        lobby = _lobbies.erase(lobby);
    }
}

void LobbyWorld::notify_member_change(
    const Lobby& lobby, const LobbyMember& member, std::uint64_t making_change,
    std::uint32_t state_change, std::vector<std::pair<std::uint64_t, Json>>& notifications) const
{
    // Everyone still in the room hears about it, including whoever did it: Steam
    // tells the game that changed its own membership too, and a client that only
    // heard about the others would have to special-case itself. Both callbacks go
    // out, because which one a game listens for is the game's business.
    for (const LobbyMember& other : lobby.members)
    {
        notifications.emplace_back(
            other.steam_id,
            chat_update_payload(lobby.id, member.steam_id, making_change, state_change));
        notifications.emplace_back(other.steam_id, data_update_payload(lobby.id, member.steam_id));
    }
}

bool LobbyWorld::answer(const Session& session, const std::string& call, const Json& args,
                        Answer& out, std::vector<std::pair<std::uint64_t, Json>>& notifications)
{
    const std::uint64_t me = session.profile().steam_id;

    // Every call is also this run learning a name: the profile is the identity the harness
    // handed this process, so whoever is speaking is a player the world now knows. That is
    // what makes a name answerable after the room they were in is gone.
    remember_player(me, session.profile().persona_name);

    if (call == kGameServerInit)
    {
        // Not answered here - the scenario decides whether a game server comes up at all -
        // but listened to, because the port a game asked for when it started a server is the
        // port its server has to be reached on when it publishes one without saying where.
        const std::int64_t port = int_member(args, "usGamePort", 0);
        if (port > 0)
        {
            bool known = false;
            for (auto& [listed_user, listed_port] : _game_ports)
            {
                if (listed_user == me)
                {
                    listed_port = static_cast<std::uint16_t>(port);
                    known = true;
                    break;
                }
            }
            if (!known)
            {
                _game_ports.emplace_back(me, static_cast<std::uint16_t>(port));
            }
        }
        return false;
    }

    if (call == kCreateLobby)
    {
        Lobby lobby;
        lobby.id = _next_lobby_id++;
        lobby.owner = me;
        lobby.max_members = int_member(args, "cMaxMembers", 4);
        if (lobby.max_members <= 0)
        {
            lobby.max_members = 4;
        }
        LobbyMember owner;
        owner.steam_id = me;
        owner.persona = session.profile().persona_name;
        lobby.members.push_back(std::move(owner));
        _lobbies.push_back(std::move(lobby));
        out = from_lobby_calling(id_value(_next_call++), lobby_created_payload(_lobbies.back().id));
        return true;
    }

    if (call == kRequestLobbyList)
    {
        out = from_lobby_calling(id_value(_next_call++), lobby_match_list_payload(_lobbies.size()));
        return true;
    }

    if (call == kGetLobbyByIndex)
    {
        const std::int64_t index = int_member(args, "iLobby", 0);
        if (index < 0 || index >= static_cast<std::int64_t>(_lobbies.size()))
        {
            // Steam hands back an invalid id for an index it does not have, which is
            // what fills a browser with nothing rather than with stale rooms.
            out = from_lobby(id_value(0));
            return true;
        }
        out = from_lobby(id_value(_lobbies[static_cast<std::size_t>(index)].id));
        return true;
    }

    if (call == kJoinLobby)
    {
        const std::uint64_t lobby_id = id_member(args, "steamIDLobby");
        Lobby* lobby = find_lobby(lobby_id);
        if (lobby == nullptr)
        {
            // A room the run has never seen: no opinion rather than an invented one.
            return false;
        }
        if (lobby->find_member(me) == nullptr)
        {
            // A full room is refused the way Steam refuses it: the enter payload says
            // Full and the member is not added. A limit of 0 is "no limit" here.
            if (lobby->max_members > 0 &&
                static_cast<std::int64_t>(lobby->members.size()) >= lobby->max_members)
            {
                out = from_lobby_calling(id_value(_next_call++),
                                         lobby_enter_payload(lobby->id, 4));
                return true;
            }
            LobbyMember member;
            member.steam_id = me;
            member.persona = session.profile().persona_name;
            // Steam keeps a "name" for every member whether or not the game set one,
            // and a roster that has to ask for a name is the common case.
            member.set("name", session.profile().persona_name);
            lobby->members.push_back(std::move(member));
            notify_member_change(*lobby, lobby->members.back(), me, kMemberEntered, notifications);
        }
        // Whatever card the target still had for this room is answered by standing in it.
        for (auto it = _invites.begin(); it != _invites.end();)
        {
            if (it->first == me && it->second.lobby == lobby->id)
            {
                it = _invites.erase(it);
            }
            else
            {
                ++it;
            }
        }
        out = from_lobby_calling(id_value(_next_call++), lobby_enter_payload(lobby->id));
        return true;
    }

    if (call == kLeaveLobby)
    {
        const std::uint64_t lobby_id = id_member(args, "steamIDLobby");
        Lobby* lobby = find_lobby(lobby_id);
        if (lobby == nullptr)
        {
            return false;
        }
        if (const LobbyMember* member = lobby->find_member(me); member != nullptr)
        {
            const LobbyMember leaving = *member;
            erase_member(*lobby, me);
            notify_member_change(*lobby, leaving, me, kMemberLeft, notifications);
            prune_empty_lobbies();
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kGetNumLobbyMembers)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        out = from_lobby(Json(static_cast<std::int64_t>(lobby->members.size())));
        return true;
    }

    if (call == kGetLobbyMemberByIndex)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        const std::int64_t index = int_member(args, "iMember", 0);
        if (index < 0 || index >= static_cast<std::int64_t>(lobby->members.size()))
        {
            out = from_lobby(id_value(0));
            return true;
        }
        out = from_lobby(id_value(lobby->members[static_cast<std::size_t>(index)].steam_id));
        return true;
    }

    if (call == kGetLobbyOwner)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        out = from_lobby(id_value(lobby->owner));
        return true;
    }

    if (call == kGetLobbyData)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        const std::string* value = lobby->find_data(as_string_member(args, "pchKey"));
        out = from_lobby(Json(value != nullptr ? *value : std::string()));
        return true;
    }

    if (call == kSetLobbyData)
    {
        Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr || lobby->owner != me)
        {
            return false;
        }
        lobby->set_data(as_string_member(args, "pchKey"), as_string_member(args, "pchValue"));
        // Everyone in the room hears about it, the member who set it included, which is
        // what the real API does and what `notify_member_change` already does for a room's
        // membership. Without this the others kept whatever they had read the last time
        // something else made them look, which for a lobby that never changes hands is
        // never - the data a game publishes about itself reaches nobody. The member field
        // is zero, because this is the room's data rather than any one member's.
        for (const LobbyMember& other : lobby->members)
        {
            notifications.emplace_back(other.steam_id, data_update_payload(lobby->id, 0));
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kGetLobbyDataCount)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        out = from_lobby(Json(static_cast<std::int64_t>(lobby->data.size())));
        return true;
    }

    if (call == kGetLobbyMemberData)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        // Steam's member-data calls are about the member the caller is: the SDK's own
        // declaration carries no user id, and the wire shows games not sending one. The
        // roster is the exception, so a named member wins where there is one.
        const std::uint64_t named = id_member(args, "steamIDUser");
        const LobbyMember* member = lobby->find_member(named != 0 ? named : me);
        if (member == nullptr)
        {
            return false;
        }
        const std::string key = as_string_member(args, "pchKey");
        if (const std::string* value = member->find(key); value != nullptr)
        {
            out = from_lobby(Json(*value));
            return true;
        }
        // A key nobody set: the member's own name is the answer a roster is after,
        // and the alternative is a list of blank rows. Steam would say "" here, so
        // this is the one place the world is more generous than the real thing.
        out = from_lobby(Json(member->persona));
        return true;
    }

    if (call == kSetLobbyMemberData)
    {
        Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        const std::uint64_t named = id_member(args, "steamIDUser");
        if (named != 0 && named != me)
        {
            return false;
        }
        LobbyMember* member = lobby->find_member(me);
        if (member == nullptr)
        {
            return false;
        }
        member->set(as_string_member(args, "pchKey"), as_string_member(args, "pchValue"));
        // The room hears about it, as it does for a room's own data - and the member field
        // names whose data changed, because that is the difference between the two
        // callbacks: LobbyDataUpdate_t says which member's entry moved, or zero for the
        // room's.
        for (const LobbyMember& other : lobby->members)
        {
            notifications.emplace_back(other.steam_id,
                                       data_update_payload(lobby->id, member->steam_id));
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kGetLobbyMemberLimit)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr)
        {
            return false;
        }
        out = from_lobby(Json(lobby->max_members));
        return true;
    }

    if (call == kSetLobbyMemberLimit)
    {
        Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr || lobby->owner != me)
        {
            return false;
        }
        const std::int64_t limit = int_member(args, "cMaxMembers", lobby->max_members);
        if (limit > 0)
        {
            lobby->max_members = limit;
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kSetLobbyJoinable || call == kSetLobbyType)
    {
        // The room is recorded, but neither of these changes what the run can be
        // asked: nothing here filters a list or refuses a join for being unjoinable, and
        // a game that is told "not joinable" and then joins anyway would be a worse lie.
        // Only the owner may change the room's own settings.
        Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr || lobby->owner != me)
        {
            return false;
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kRequestLobbyData)
    {
        if (find_lobby(id_member(args, "steamIDLobby")) == nullptr)
        {
            return false;
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kSetLobbyGameServer)
    {
        Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr || lobby->find_member(me) == nullptr)
        {
            return false;
        }
        lobby->has_game_server = true;
        lobby->game_server_ip = static_cast<std::uint32_t>(int_member(args, "unGameServerIP", 0));
        lobby->game_server_port =
            static_cast<std::uint16_t>(int_member(args, "unGameServerPort", 0));
        lobby->game_server_id = id_member(args, "steamIDGameServer");

        // A game is allowed to publish its server without saying where it is and expect
        // Steam to fill that in. Spacewar does exactly that, and the client it then sends
        // to has nothing to dial - which is what "Failed sending data to server" is. The
        // address a run is reachable at is the machine it is standing on, and the port is
        // the one the game itself asked for when it started the server.
        if (lobby->game_server_ip == 0)
        {
            lobby->game_server_ip = kLoopback;
        }
        if (lobby->game_server_port == 0)
        {
            for (const auto& [listed_user, listed_port] : _game_ports)
            {
                if (listed_user == me)
                {
                    lobby->game_server_port = listed_port;
                    break;
                }
            }
        }
        if (lobby->game_server_id == 0)
        {
            // The id is the other half of the same thing. A client addresses its packets to
            // the game server's own id, and a payload that leaves it zero leaves the client
            // it reaches with nothing to dial - which is why a guest that was told about a
            // game server sat on its lobby screen and never tried.
            lobby->game_server_id = game_server_id_of(me);
        }

        // Everyone in the room hears about it, including the game that put the server up:
        // it is a client as well as a host, and the one thing a client needs to connect is
        // the address in this payload. Steam tells the setter too, and a host that only
        // heard about the others would have to special-case itself out of its own room.
        for (const LobbyMember& other : lobby->members)
        {
            notifications.emplace_back(other.steam_id, lobby_game_created_payload(*lobby));
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kGetLobbyGameServer)
    {
        const Lobby* lobby = find_lobby(id_member(args, "steamIDLobby"));
        if (lobby == nullptr || !lobby->has_game_server)
        {
            // A room with no server yet is not an error: it is a room whose owner has
            // not started the game, and Steam reports exactly that.
            return false;
        }
        Json values = Json::object();
        values["punGameServerIP"] = Json(static_cast<std::int64_t>(lobby->game_server_ip));
        values["punGameServerPort"] = Json(static_cast<std::int64_t>(lobby->game_server_port));
        values["psteamIDGameServer"] = id_value(lobby->game_server_id);
        Answer answer = from_lobby(Json(true));
        answer.out = std::move(values);
        out = std::move(answer);
        return true;
    }

    if (call == kInviteUserToLobby)
    {
        // The invite path a game names a target on. The overlay's friend picker reaches
        // the same method, so the two cannot disagree about who may be invited.
        out = from_lobby(Json(invite_friend(session, id_member(args, "steamIDLobby"),
                                            id_member(args, "steamIDInvitee"), notifications)));
        return true;
    }

    if (call == kGetFriendPersonaName)
    {
        // The roster asks for the people in it by Steam id. A name comes from the room when
        // one of them is in it - a game can name a member, and that name is the room's - and
        // from this run's own record of the players it has heard from otherwise, because a
        // roster is drawn from ids collected over a whole session and most of them are not
        // standing anywhere by the time it is drawn.
        const LobbyMember* member = find_member_anywhere(id_member(args, "steamIDFriend"));
        if (member != nullptr && !member->persona.empty())
        {
            out = from_lobby(Json(member->persona));
            return true;
        }
        const std::string known = player_name(id_member(args, "steamIDFriend"));
        if (known.empty())
        {
            // Nobody this run has ever heard from: no opinion rather than an invented name,
            // and the call is reported as one nobody answered.
            return false;
        }
        out = from_lobby(Json(known));
        return true;
    }

    if (call == kGetAuthSessionTicket)
    {
        // A game asks for a ticket to send to whoever it wants to play with, and gets a
        // handle to cancel it by later. The bytes are opaque to the game: it copies them
        // into its own buffer, tells the other end how long they are, and that is all it
        // can do with them - which is why the buffer is an out-parameter and the length
        // comes back beside it.
        Json values = Json::object();
        values["pTicket"] = Json(kMockTicketHex);
        values["pcbTicket"] = Json(kMockTicketBytes);
        Answer answer = from_lobby(Json(kMockAuthTicketHandle));
        answer.out = std::move(values);
        out = std::move(answer);
        return true;
    }

    if (call == kBeginAuthSession || call == kUserBeginAuthSession)
    {
        // A game server has been handed a ticket by a player and asks what to make of it,
        // and a player asks the same about the peer it is about to play with. Nothing here
        // refuses anyone, and the answer either side acts on is a callback: it is told who
        // the ticket belongs to and that it is good, which is what lets the player in. The
        // server finds the player it was waiting for by that id; so does a client, whose
        // auth player would otherwise wait out the game's own ticket timeout and be dropped.
        //
        // Which of the two asked is carried on the answer, because the end that asked is the
        // end whose callback object should hear it - and a process that hosts is both ends at
        // once, with an object registered for each. See bridge/protocol.hpp and, for what the
        // stub does with it, bridge/synth.hpp.
        const std::uint64_t user = id_member(args, "steamID");
        const char* side = call == kBeginAuthSession ? kSideGameServer : kSideClient;
        notifications.emplace_back(me, validate_auth_ticket_payload(user, side));
        out = from_lobby(Json(kAuthSessionResponseOk));
        return true;
    }

    if (call == kGameServerGetSteamID)
    {
        // The identity a server is known by, which is what a client addresses its packets to
        // and what the room published as its game server.
        out = from_lobby(id_value(game_server_id_of(me)));
        return true;
    }

    if (call == kSendP2PPacket)
    {
        // The bytes arrive as hex, which is how the wire carries a buffer - see the layouts'
        // "bytes" kind and the marshalling in bridge/synth.hpp. Nothing is checked about the
        // destination: Steam would refuse a peer it does not know, but a run that did would
        // be inventing a rule the games cannot see anyway.
        const std::uint64_t to = id_member(args, "steamIDRemote");
        const std::int32_t channel = static_cast<std::int32_t>(int_member(args, "nChannel", 0));
        // Who the receiver is told this came from: the end of this process that put it on
        // the wire, which is the handle the call was made through - the same thing that
        // says which queue a read is for, and for the same reason. Reading it off the
        // destination is what this used to do, and it is wrong in both directions: a
        // process that hosts has a customer and a game server, and the game's own ticket
        // exchange sends from the customer's object to another player. Stamped with the
        // game server's id instead, that packet arrives looking like something the server
        // sent - which is a client that cannot read it and a peer that never gets the
        // ticket it is waiting for.
        const std::uint64_t from =
            endpoint_of(me, static_cast<std::int32_t>(int_member(args, "hSteamUser", 0)));
        const std::uint64_t recipient = user_of(to);

        // Marked here, because this is the one place that knows both ends: the session
        // making the call and the session the packet is addressed to. Same session means
        // the packet never leaves the machine, which is the case the queue serves first.
        queue_packet(to, from, channel, as_string_member(args, "pubData"), me == recipient);

        // Steam asks a game whether it will talk to a peer it has not heard from before, and
        // a server that is never asked has no client to hand the packet to - which is what
        // "Received unknown message on our listen socket" is.
        if (first_contact(from, recipient))
        {
            notifications.emplace_back(recipient, session_request_payload(from));
        }
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kGameServerGetHSteamUser || call == kGameServerGetHSteamPipe)
    {
        // The handle this process's game server answers under. Real Steam gives the game
        // server a user of its own beside the customer's, and that handle is what a packet
        // read through ISteamNetworking can be attributed back to. The customer's own end
        // is answered by the session, which is where it has always been answered.
        out = from_lobby(Json(static_cast<std::int64_t>(kGameServerHSteamUser)));
        return true;
    }

    if (call == kIsP2PPacketAvailable)
    {
        const std::int32_t channel = static_cast<std::int32_t>(int_member(args, "nChannel", 0));
        const std::int32_t user = static_cast<std::int32_t>(int_member(args, "hSteamUser", 0));
        const P2PPacket* packet = peek_packet(me, user, channel);
        if (packet == nullptr)
        {
            // An empty queue is not an opinion about anything: the stub's own default
            // already answers "nothing waiting", which is what a game expects.
            return false;
        }
        Json values = Json::object();
        values["pcubMsgSize"] = Json(static_cast<std::int64_t>(packet->bytes.size() / 2u));
        Answer answer = from_lobby(Json(true));
        answer.out = std::move(values);
        out = std::move(answer);
        return true;
    }

    if (call == kReadP2PPacket)
    {
        const std::int32_t channel = static_cast<std::int32_t>(int_member(args, "nChannel", 0));
        const std::int32_t user = static_cast<std::int32_t>(int_member(args, "hSteamUser", 0));
        const P2PPacket* packet = peek_packet(me, user, channel);
        if (packet == nullptr)
        {
            return false;
        }
        // Copied out before the queue drops it, because the next read is a different
        // packet: the bytes go back as hex and the stub writes them into the game's buffer.
        // The copy is what the order here is for - `drop_packet` moves on to the next
        // packet, so what the game gets must be out of the queue first.
        Json values = Json::object();
        values["pubDest"] = Json(packet->bytes);
        values["pcubMsgSize"] = Json(static_cast<std::int64_t>(packet->bytes.size() / 2u));
        values["psteamIDRemote"] = id_value(packet->remote);
        drop_packet(me, user, channel);
        Answer answer = from_lobby(Json(true));
        answer.out = std::move(values);
        out = std::move(answer);
        return true;
    }

    if (call == kAcceptP2PSession)
    {
        // Accepting is the game's answer; the world already queued the packet, so there is
        // no session bookkeeping to change here.
        out = from_lobby(Json(true));
        return true;
    }

    if (call == kCloseP2PSession)
    {
        // Closing a session forgets that the two ends have met. A later send is a new
        // session to Steam, so the target is asked to accept it again rather than being
        // treated as somebody this run has already heard from.
        const std::uint64_t remote = id_member(args, "steamIDRemote");
        const std::uint64_t local =
            endpoint_of(me, static_cast<std::int32_t>(int_member(args, "hSteamUser", 0)));
        _contacts.erase(
            std::remove_if(_contacts.begin(), _contacts.end(),
                           [&](const std::pair<std::uint64_t, std::uint64_t>& contact)
                           {
                               return (contact.first == local && contact.second == remote) ||
                                      (contact.first == remote && contact.second == local);
                           }),
            _contacts.end());
        out = from_lobby(Json(true));
        return true;
    }

    return false;
}

} // namespace steammock
