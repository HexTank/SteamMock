# Protocol

Two frames per call: a request, then the reply to it. Everything is UTF-8 JSON inside a length
prefix, so a transcript is readable and both ends can be written in an afternoon.

## Framing

```
+--------+--------+--------+--------+-------------------------------+
| length (uint32, little endian)    | UTF-8 JSON payload …          |
+--------+--------+--------+--------+-------------------------------+
```

* The length counts the payload only, and never includes itself.
* `0`, and anything above 4 MiB or 4 194 304 bytes, which is `kMaxFrameBytes`, is a protocol error.
  Both sides refuse rather than allocate.
* One frame is one message. A reader that sees two frames in one `read` must handle both.
* The framing and the messages have one definition, in `include/bridge/frame.hpp` and
  `include/bridge/protocol.hpp`, which the stub and the backend both link. `end_to_end` is the test
  that drives them against each other over a real socket.

## Messages

Every message has `type`, and `v` for the protocol version, currently `1`.

### `hello`: stub to backend, immediately after connecting

| Field | Meaning |
| --- | --- |
| `exe` | Executable file name, for match rules and for the transcript. |
| `arch` | `x64` or `x86`. |
| `pid` | Windows process id. |
| `module` | A fixed label for the stub, currently `steam_api stub`. It does not name the build. |
| `profile` | Optional. The profile this game asks for by name, sent when `STEAMMOCK_PROFILE` is set. It wins over every match rule, and a name the scenario does not define refuses the connection. |

### `welcome`: backend to stub

| Field | Meaning |
| --- | --- |
| `session` | Session id, a short hex string, unique per connection. |
| `profile` | Name of the profile the session was matched to. |

### `call`: stub to backend

| Field | Meaning |
| --- | --- |
| `seq` | Per-connection counter. The reply must carry the same number. |
| `name` | The exported function name, exactly as games import it. |
| `args` | Object of the call's arguments, keyed by the names in the IDL. |
| `session` | Session id from the welcome, echoed back for the transcript. |

One argument is not in the IDL. A `SteamAPI_ISteamNetworking_*` call made through a `hSteamUser`
handle other than `0` carries that handle in `args` as `hSteamUser`.
A process that hosts has a customer's `ISteamNetworking` and a game server's, both handed out for
the same version string, and neither interface takes a user in any of its arguments, so the handle
is the only thing that says which end asked. The end a read is served from and the end a send is
stamped with are both read off it.

### `reply`: backend to stub

| Field | Meaning |
| --- | --- |
| `seq` | Same as the request. A reply for another sequence is ignored. |
| `answer` | `"handled"`, or `"default"` for "no opinion, use your default". |
| `ret` | Only when handled: the return value. |
| `out` | Only when handled: object of out-parameter names to new values. |
| `events` | Optional. An array of callbacks to hand the game on its next `RunCallbacks`, whether or not this call was answered. |

`answer: "default"` is the important one. It is how the backend says "I know this call and I am not
going to answer it", which is not the same as failing. The stub then returns what it would return
with Steam not running, and records the call as unanswered.

An entry in `events` is `{"event": "<callback name>", "in": {...}}`, where `in` carries the payload's
fields. An entry may also carry `"side": "game server"` or `"side": "client"` when the payload belongs
to one end of a process that hosts; one without a `side` is the customer's. The stub queues these and
delivers them through the game's own callback registry, never from inside the call that happened to
carry them.

### `bye`: stub to backend

The backend accepts a `bye` from a stub and closes the connection; it does not send one. EOF means the
same thing, and is the normal way a game leaves, because the stub closes its socket rather than
writing a goodbye.

## Types

The IDL's type table, and how each one travels:

| IDL type | C++ | JSON | Default when unanswered |
| --- | --- | --- | --- |
| `void` | `void` | none | none |
| `bool` | `bool` | `true` / `false`, and it also accepts `1` / `0` | `false` |
| `int32` | `std::int32_t` | number | `0` |
| `uint32` | `std::uint32_t` | number | `0` |
| `int64` | `std::int64_t` | number | `0` |
| `uint64` | `std::uint64_t` | number | `0` |
| `float` | `float` | number | `0.0f` |
| `double` | `double` | number | `0.0` |
| `cstring` | `const char*` | string, or `null` | `""`, never `nullptr` |
| `opaque_ptr` | `void*` | number, the address | `nullptr` |

Whole numbers stay whole. The C++ parser keeps integers away from `double`, so a 17-digit Steam id
arrives exactly. Pointers travel as integers because the backend has no business following them. It
can still correlate them, which is what a pass-through needs.

The writer is exact in both directions of that table. It emits the fewest digits that still read
back as the identical `double`, so a transcript shows `"ms":0.164` rather than
`"ms":0.16400000000000001`. The parser is the looser half. See the limitations in
`docs/architecture.md`.

## Out-parameters

A parameter with `"dir": "out"` travels twice:

1. the stub sends the value the game's variable currently holds, or `null` if the game passed a null
   pointer, in which case the stub never dereferences it;
2. if the reply's `out` object has that name, the stub writes the new value back through the pointer.

Omitting the name leaves the caller's value untouched, which is how "the backend only answers what it
cares about" works for out-parameters too. Real Steam leaves the caller's variable alone when a stat
name is unknown, and so does this.

## Versioning

`v` is written by both sides on every message, and carries the version the build was made with.
Nothing refuses a mismatch today: the field is there so a future shape change can be detected rather
than misread. Adding a message type or a field does not need a version bump; changing the meaning of
an existing one does.
