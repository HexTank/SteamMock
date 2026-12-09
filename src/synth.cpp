// ---------------------------------------------------------------------------
//  synth.cpp - the one copy of the marshalling every generated slot shares.
// ---------------------------------------------------------------------------
//  The generated interface file declares one class per version string, whose
//  virtuals are the interface's slots in order - so the vtable is the compiler's
//  and with it the calling convention. What a slot does with its arguments is
//  the same for every slot, though, and only the *shape* of them differs, which
//  the compiler works out per signature. This is the part that does not differ:
//  turn packed arguments into a request, send it, hand back what came.
//
//  It lives here rather than in bridge/synth.hpp on purpose. A header would put
//  a copy of it into each of the signatures the generated file declares, which
//  is what made the synthesized objects larger than everything else in the DLL
//  put together - see docs/development.md, "Interface layouts".

#include "bridge/synth.hpp"

// For the structured-exception guard around a callback call: an access violation is
// not a C++ exception, so this is the platform's own mechanism or nothing.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "bridge/log.hpp"
#include "bridge/protocol.hpp"

namespace steammock
{
namespace
{

// One packed argument as the request carries it. The names travel with the
// values rather than inside them, so a kind is only ever a question of how to
// spell the value a declaration already gave us.
Json packed_value(const Arg& argument)
{
    if (const bool* value = std::get_if<bool>(&argument))
    {
        return Json(*value);
    }
    if (const std::int64_t* value = std::get_if<std::int64_t>(&argument))
    {
        return Json(*value);
    }
    // The one that used to need a cast: a value whose top bit is set is written
    // as the unsigned number it is, and the reply readers ask for it back that way.
    if (const std::uint64_t* value = std::get_if<std::uint64_t>(&argument))
    {
        return Json(*value);
    }
    if (const double* value = std::get_if<double>(&argument))
    {
        return Json(*value);
    }
    if (const char* const* value = std::get_if<const char*>(&argument))
    {
        return *value == nullptr ? Json() : Json(*value);
    }
    // A value the wire cannot carry, or an out-parameter nobody passed - the same
    // null the wire has for both.
    return Json();
}

} // namespace

// The calls a game can make through two objects that answer to the same name, where
// nothing in the arguments says which one it used. A process that hosts has a customer
// and a game server, each with its own ISteamNetworking, and a packet read through one
// of them cannot be told from a packet read through the other by anything else on this
// wire - so these calls carry the user handle they were made through, and the world
// reads the queue of the end that asked. Only these: every other call is answered for
// the interface it names.
bool needs_user_handle(const char* call) noexcept
{
    constexpr const char* kPrefix = "SteamAPI_ISteamNetworking_";
    if (call == nullptr)
    {
        return false;
    }
    for (std::size_t index = 0; kPrefix[index] != '\0'; ++index)
    {
        if (call[index] != kPrefix[index])
        {
            return false;
        }
    }
    return true;
}

bool run_slot(std::int32_t hSteamUser, const SlotInfo& info, const Arg* args, std::size_t count,
              Json& reply) noexcept
{
    try
    {
        Json request = Json::object();
        for (std::size_t index = 0; index < count; ++index)
        {
            request[name_at(info, index)] = packed_value(args[index]);
        }
        if (hSteamUser != 0 && needs_user_handle(info.call))
        {
            // The handle this was called through, under the name the SDK's own accessor
            // calls it by - the same word, because it is the same fact.
            request["hSteamUser"] = Json(hSteamUser);
        }
        return invoke(info.call, request, reply);
    }
    catch (...)
    {
        // Never let an exception cross into the game: a slot that cannot send
        // its call is a slot nobody answered, which is what false means here.
        return false;
    }
}

// ---------------------------------------------------------------------------
//  What the game registered, and what wants one of those payloads.
// ---------------------------------------------------------------------------
//  RegisterCallback hands over a callback object and an id, RegisterCallResult an
//  object and the call handle the game was given: both are remembered here, under
//  a lock, because a game may register from one thread and pump from another.
//  Delivery happens in RunCallbacks - the game's own thread, inside the game's own
//  call - so nothing here runs on a thread the game does not know about.

namespace
{

constexpr std::size_t kMaxEventsPerPump = 64;

// Recursive, and held across a delivery rather than only across the lookup: a payload
// is handed to a game's own object, and the game may unregister - and destroy - that
// object while the delivery is on its way to it. See `deliver_one` for what that cost
// and why the lock is recursive: the call is into the game's code, which may come back
// in here to register or unregister before it returns.
std::recursive_mutex& registry_mutex() noexcept
{
    static std::recursive_mutex mutex;
    return mutex;
}

// Not `noexcept`, unlike the mutex above: building these two maps allocates on first
// use, and every caller of them is inside a `try` that is meant to swallow that - a
// `noexcept` here would terminate the game's process instead of letting the catch run.
//
// Several objects can be registered for one callback id, and which of them hears a payload
// is the whole of what this registry is for. A process that hosts registers
// ValidateAuthTicketResponse_t on both of its halves - its game server, and its client once
// per peer - so one id can have three objects on it in one process, and the answer to a
// ticket check belongs to the end that asked. That end's object is the FIRST registered,
// because a hosting process's game server comes up before its client has any peers at all:
// the answer carries the side it was asked from (bridge/protocol.hpp) and that picks it.
// Every other payload is the customer's and goes to the LAST object registered - which is
// what this registry has always done, and what a hosted game's two LobbyDataUpdate_t
// objects need, because with both of them called that game's lobby stops starting games.
//
// The first rule going wrong is what leaves a player out of a three-player match: its
// ticket comes back validated and the game server is never told, so the player sits in the
// lobby until the game's own 30-second ticket timeout and then leaves. What a run leaves
// behind to read it back: "callback id N: first/adding ... wants M bytes" at registration,
// and "delivering ... to the first/last of K callback(s)" at delivery.
std::map<std::int32_t, std::vector<void*>>& callbacks_by_id()
{
    static std::map<std::int32_t, std::vector<void*>> by_id;
    return by_id;
}

// One object per call handle, though: a handle names the call whose result the game
// registered for, so there is no second object a result could be meant for.
std::map<std::uint64_t, void*>& results_by_call()
{
    static std::map<std::uint64_t, void*> by_call;
    return by_call;
}

// Who a payload is about, when it says: a validation response names the player it is
// for, and delivery is where that has to be readable - "which id, to which object" is
// the whole of who heard about what.
std::string subject_of(const Json* fields)
{
    if (fields == nullptr)
    {
        return std::string();
    }
    const Json* id = json_member(*fields, "m_SteamID");
    if (id == nullptr || !id->is_number())
    {
        return std::string();
    }
    return " for steam id " + std::to_string(as_uint64(*id));
}

// What an object says it wants, or zero when it does not say - which is what a
// hand-written object in a test does, and those are called.
std::size_t wanted_size(void* object) noexcept;

// A vtable slot holds a member function, so on x86 it takes `this` in ECX and pops
// its own arguments - a plain function pointer would be the caller's convention
// and would corrupt the stack. On x64 there is one convention and nothing to say.
#if defined(_M_IX86)
#define STEAMMOCK_MEMBER_CALL __thiscall
#else
#define STEAMMOCK_MEMBER_CALL
#endif

// CCallbackBase is Run(pvParam) first and Run(pvParam, bIOFailure, hSteamAPICall)
// second: the SDK exports that order and other people link against it, so a call
// result is the second slot and a plain callback the first.
using RunFunction = void(STEAMMOCK_MEMBER_CALL*)(void* self, void* payload, bool io_failure,
                                                 std::uint64_t call);
using RunPayloadFunction = void(STEAMMOCK_MEMBER_CALL*)(void* self, void* payload);

// The third slot: how big a payload this object wants. It is the SDK's own filter -
// several objects can be registered for one id, and this is what tells the one that
// wants this event from the ones that were registered for the id and want something
// else - so an object whose answer is not this payload's size is not called with it.
using SizeFunction = std::int32_t(STEAMMOCK_MEMBER_CALL*)(void* self);

static_assert(sizeof(RunFunction) == sizeof(void*), "a vtable slot is one pointer");
static_assert(sizeof(RunPayloadFunction) == sizeof(void*), "a vtable slot is one pointer");
static_assert(sizeof(SizeFunction) == sizeof(void*), "a vtable slot is one pointer");

// What an object says it wants, or zero when it does not say - which is what a
// hand-written object in a test does, and those are called.
std::size_t wanted_size(void* object) noexcept
{
    void* const* const vtable = *reinterpret_cast<void* const* const*>(object);
    if (vtable == nullptr || vtable[2] == nullptr)
    {
        return 0;
    }
    const SizeFunction size = reinterpret_cast<SizeFunction>(vtable[2]);
    const std::int32_t bytes = size(object);
    return bytes > 0 ? static_cast<std::size_t>(bytes) : 0u;
}

// An object that does not answer the size query is called; one that answers with
// another size is not. That is the SDK's own filter, and it is what keeps a payload
// from reaching an object that registered for the id but wants something else.
bool wants_payload(void* object, std::size_t payload_size) noexcept
{
    const std::size_t wanted = wanted_size(object);
    return wanted == 0u || wanted == payload_size;
}

void call_object(void* object, const EventInfo& event, const Json* fields, std::uint64_t call,
                 bool call_result) noexcept
{
    // Zeroed, and as large as `kMaxEventBytes`: the generated asserts beside each
    // payload in the layouts are what keep that bound honest, so a file that grows
    // past it fails the build rather than writing past the end of this.
    alignas(std::uint64_t) unsigned char payload[steammock::kMaxEventBytes] = {};
    if (fields != nullptr)
    {
        event.fill(*fields, payload);
    }

    void* const* const vtable = *reinterpret_cast<void* const* const*>(object);
    if (vtable == nullptr)
    {
        return;
    }
    // Each slot takes its own argument list, and on x86 the callee pops what it was
    // declared with - so a callback gets called as a callback and a call result as
    // a call result, rather than one of them being handed the other's stack.
    if (call_result)
    {
        if (vtable[1] == nullptr)
        {
            log_write(LogLevel::warn, "a callback object has no slot to run a call result in");
            return;
        }
        const RunFunction run = reinterpret_cast<RunFunction>(vtable[1]);
        run(object, payload, false, call);
        return;
    }
    if (vtable[0] == nullptr)
    {
        log_write(LogLevel::warn, "a callback object has no slot to run a callback in");
        return;
    }
    const RunPayloadFunction run = reinterpret_cast<RunPayloadFunction>(vtable[0]);
    run(object, payload);
    // Said after the game's own code has run and returned, so a payload that goes in
    // and does not come back - a handler that never returns - is visible as itself
    // rather than as a missing line somewhere else.
    log_write(LogLevel::debug, "the game returned from a " + std::string(event.name) + " callback");
}

// A structured exception is not a C++ one, so the `catch (...)` in `deliver_one` never
// sees an access violation: a fault while a game's callback runs - or in the two lines
// above that read the callback object's own vtable - leaves the stub and arrives as the
// game's crash. That is exactly what the host's own exception translator reported, and
// there is no debugger here, so this runs the call under SEH to say what happened: the
// code and the faulting address go to the log, and the filter returns CONTINUE_SEARCH,
// so the fault still ends up where it was already going. Swallowing it would hide the
// one fact worth having.
void report_callback_fault(unsigned long code, const void* address) noexcept
{
    // Nothing here allocates, and that is the point. This runs inside the `__except`
    // filter expression, while the fault is still in flight and before anything has
    // unwound: a std::string built here - which is what this used to do, one
    // character at a time - can fault again or take a lock the faulting thread
    // already holds, and turn the report of one crash into a second and less legible
    // one. The text goes into a fixed buffer instead. What is left with an allocator
    // is the line `log_write` builds for every other message in this tree, and that
    // one is noexcept and loses its own failures rather than letting them out.
    char text[96] = {};
    std::snprintf(text, sizeof(text), "a callback faulted: exception 0x%08lx at %p", code, address);
    log_write(LogLevel::error, text);
}

void call_object_guarded(void* object, const EventInfo& event, const Json* fields,
                         std::uint64_t call, bool call_result) noexcept
{
    // No local with a destructor in here on purpose: MSVC refuses `__try` in a
    // function that needs object unwinding, which is why this is a function of its
    // own rather than a guard wrapped around the body of `call_object`.
    __try
    {
        call_object(object, event, fields, call, call_result);
    }
    __except (report_callback_fault(static_cast<unsigned long>(GetExceptionCode()),
                                    GetExceptionInformation()->ExceptionRecord->ExceptionAddress),
              EXCEPTION_CONTINUE_SEARCH)
    {
        // Not reached: the filter always continues the search, and `__except` wants
        // a handler regardless.
    }
}

// One event, as the backend spells it: the payload's name, and either the call it
// completes, the callback id it belongs to, or neither - in which case it is
// something that happened to a game rather than an answer to something it asked.
void deliver_one(const Json& event) noexcept
{
    // `noexcept`, because this runs inside a game's own `RunCallbacks` and a
    // throw out of it would be a throw into the game. What it does with a payload
    // allocates - the event's name is copied to be looked up, and every log line
    // is built as a string - so the whole of it is guarded, and the one thing the
    // handler may do is call a logger that catches its own failures and never
    // lets one out. A payload that cannot be delivered is dropped, loudly, rather
    // than taking the game down.
    try
    {
        const Json* name = json_member(event, "event");
        if (name == nullptr || !name->is_string())
        {
            return;
        }
        const EventInfo* info = find_event(as_string(*name).c_str());
        if (info == nullptr)
        {
            log_write(LogLevel::warn, "an event the layouts do not declare: " + as_string(*name));
            return;
        }

        const Json* fields = json_member(event, "in");

        // The registry lock is held across the call at the bottom of this, not only
        // across the lookup, and that is a fix rather than a style choice. It used to
        // be released in between, with the object's address copied into a local: the
        // game could unregister that object - and destroy it, which is what an
        // unregistered callback's owner does next - in the window while this thread was
        // on its way to calling it, and the vtable read and the call would both go
        // through a pointer to freed memory. Holding the lock means an unregister waits
        // for the delivery in flight instead of racing it. It is recursive because the
        // call is into the game's own code, which may come back in here to register or
        // unregister another object before it returns.
        const std::scoped_lock lock(registry_mutex());

        const Json* handle = json_member(event, "call");
        const Json* id = json_member(event, "id");
        // Whether the payload names a call, which is not the same question as whether
        // a result is registered for it: an event that completes a call nobody
        // registered a result for is a dropped call result, and saying "(callback N)"
        // about it named the callback id and hid the handle that was dropped.
        const bool names_a_call = handle != nullptr && handle->is_number();
        void* object = nullptr;
        std::uint64_t call = 0;
        bool call_result = false;
        if (names_a_call)
        {
            call = as_uint64(*handle);
            const auto found = results_by_call().find(call);
            if (found != results_by_call().end())
            {
                object = found->second;
                call_result = true;
            }
        }
        else
        {
            // The id the payload names, or - for one that is not an answer to anything,
            // like a room changing or a packet arriving - the one the SDK gives it,
            // which is what a game registered under when it said it wanted to hear
            // about this.
            const std::int32_t wanted = id != nullptr && id->is_number()
                                            ? static_cast<std::int32_t>(as_int64(*id))
                                            : info->callback;
            const auto found = callbacks_by_id().find(wanted);
            if (found != callbacks_by_id().end() && !found->second.empty())
            {
                // Which object hears it. An answer to a game server's ticket check is for
                // the end that asked, and that end is the first registered - a hosting
                // process's game server comes up before its client has any peers.
                // Everything else is the customer's and goes to the last registered.
                // Either way the object has to say it wants a payload this size; one that
                // wants another size registered for the same id is not called with it.
                const bool for_game_server = as_string_member(event, "side") == kSideGameServer;
                const std::size_t payload_size = static_cast<std::size_t>(info->size);
                std::size_t index = found->second.size();
                if (for_game_server)
                {
                    for (std::size_t i = 0; i < found->second.size(); ++i)
                    {
                        if (wants_payload(found->second[i], payload_size))
                        {
                            index = i;
                            break;
                        }
                    }
                }
                else
                {
                    for (std::size_t i = found->second.size(); i-- > 0;)
                    {
                        if (wants_payload(found->second[i], payload_size))
                        {
                            index = i;
                            break;
                        }
                    }
                }
                if (index == found->second.size())
                {
                    log_write(LogLevel::warn,
                              "no callback registered for id " + std::to_string(wanted) +
                                  " wants " + std::to_string(payload_size) + " bytes");
                    return;
                }
                object = found->second[index];
                log_write(LogLevel::debug,
                          "delivering " + as_string(*name) + subject_of(fields) + " (" +
                              std::to_string(info->size) + " bytes) to the " +
                              (for_game_server ? "first" : "last") + " of " +
                              std::to_string(found->second.size()) +
                              " callback(s) registered for id " + std::to_string(wanted) +
                              (for_game_server ? " - a game server's answer" : std::string()));
            }
        }

        if (object == nullptr)
        {
            // Nobody is waiting: a result the game never registered, one it has already
            // unregistered, or something it never asked to hear about. The real SDK
            // drops those too - but it says so, because an event that goes nowhere is
            // the hardest kind of silence.
            log_write(LogLevel::warn,
                      "an event nobody is waiting for: " + as_string(*name) +
                          (names_a_call
                               ? " (the call result for handle " + std::to_string(call) + ")"
                               : " (callback " + std::to_string(info->callback) + ")"));
            return;
        }
        // One object, the one this registry has always called: the change to calling every
        // object registered for an id is the fix for the player this harness leaves out of
        // a match, and it is not this commit - a hosted process registers several objects
        // for one lobby id, and calling all of them stops that game's lobby dead.
        call_object_guarded(object, *info, fields, call, call_result);
    }
    catch (...)
    {
        // A literal, so building the message cannot allocate on the way in, and
        // `log_write` catches its own failures: nothing here can throw again.
        log_write(LogLevel::error, "a payload could not be delivered");
    }
}

} // namespace

void callback_registered(void* object, std::int32_t id) noexcept
{
    try
    {
        // What the object wants is asked *before* the lock, because asking is a virtual
        // call into the game's own object: a handler that registered another callback
        // from inside its own GetCallbackSizeBytes would come back for this mutex, and
        // it is recursive for the delivery path rather than for a call made while the
        // registry is being written. The object is alive during its own registration -
        // the game is inside RegisterCallback with it - so nothing is lost by asking now.
        //
        // Said beside the address, which is where the other line about this object goes:
        // this is one of the few paths in all of this with no other line, and one id can
        // have several objects on it. A process that runs a game server inside a game has
        // both sides registering callbacks, and the client's half registers one per peer,
        // so how many are on an id and which of them the next payload is for is worth
        // being able to read back. The addresses are here to tell the objects apart: they
        // are the only thing about them we can see.
        const std::string address = std::to_string(reinterpret_cast<std::uintptr_t>(object));
        const std::string wants = " wants " + std::to_string(wanted_size(object)) + " bytes";

        const std::scoped_lock lock(registry_mutex());
        std::vector<void*>& objects = callbacks_by_id()[id];
        if (std::find(objects.begin(), objects.end(), object) != objects.end())
        {
            // Registering one object twice for one id would have it called twice, which
            // no game asks for and a handler that counts events would not survive.
            log_write(LogLevel::debug, "callback id " + std::to_string(id) + ": " + address +
                                           " is already registered");
            return;
        }
        if (objects.empty())
        {
            log_write(LogLevel::debug,
                      "callback id " + std::to_string(id) + ": first, " + address + wants);
        }
        else
        {
            log_write(LogLevel::debug, "callback id " + std::to_string(id) + ": adding " + address +
                                           wants + " beside " + std::to_string(objects.size()) +
                                           " other(s)");
        }
        objects.push_back(object);
    }
    catch (...)
    {
        // A registry that cannot grow is a game that gets no callbacks, which is what it
        // gets with no backend at all - but it says so now. Crossing the DLL boundary with
        // a `catch (...)` is the deliberate part: this must not throw into the game.
        // `log_write` is noexcept and loses its own allocation failures, so saying so
        // cannot become the throw it is here to prevent.
        log_write(LogLevel::error, "the stub could not remember a callback registration");
    }
}

void callback_unregistered(void* object) noexcept
{
    try
    {
        const std::scoped_lock lock(registry_mutex());
        // By object, because that is all UnregisterCallback is given: the id lives
        // in the object the game handed us, and it is not ours to read. An object can
        // only have been registered under the ids it was registered for, so every list
        // that holds it is the right one to take it out of.
        for (auto entry = callbacks_by_id().begin(); entry != callbacks_by_id().end();)
        {
            std::vector<void*>& objects = entry->second;
            objects.erase(std::remove(objects.begin(), objects.end(), object), objects.end());
            if (objects.empty())
            {
                entry = callbacks_by_id().erase(entry);
            }
            else
            {
                ++entry;
            }
        }
    }
    catch (...)
    {
        // The registry is the stub's, not the game's - but an object the game believes it
        // unregistered and this still holds is one it may destroy, and the next payload
        // for that id would go to freed memory. Silence here is the expensive kind.
        log_write(LogLevel::error, "the stub could not forget a callback registration");
    }
}

void call_result_registered(void* object, std::uint64_t call) noexcept
{
    try
    {
        const std::scoped_lock lock(registry_mutex());
        results_by_call()[call] = object;
    }
    catch (...)
    {
        log_write(LogLevel::error, "the stub could not remember a call result");
    }
}

void call_result_unregistered(void* object, std::uint64_t call) noexcept
{
    try
    {
        const std::scoped_lock lock(registry_mutex());
        const auto found = results_by_call().find(call);
        if (found != results_by_call().end() && found->second == object)
        {
            results_by_call().erase(found);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch) - the registry is the stub's, not the game's
    {
    }
}

void deliver_events() noexcept
{
    try
    {
        // Bounded, so a scenario that queued a burst drains in one pump and a game
        // that is not pumping cannot be walked over a queue that keeps growing.
        Json event;
        for (std::size_t delivered = 0; delivered < kMaxEventsPerPump; ++delivered)
        {
            if (!Client::instance().take_event(event))
            {
                return;
            }
            // Said out loud, because a payload that comes out of the queue and then does
            // nothing is the one thing here that is otherwise invisible.
            const Json* name = json_member(event, "event");
            log_write(LogLevel::debug,
                      "taking a payload out of the queue to hand over: " +
                          (name != nullptr && name->is_string() ? as_string(*name)
                                                                : std::string("<no name>")));
            deliver_one(event);
        }
    }
    catch (...) // NOLINT(bugprone-empty-catch) - a payload that cannot be handed over is said so inside
    {
    }
}

} // namespace steammock
