# SmGui source menus

Date: 2026-12-14

SmGui lets a source module use the same menu handler in the desktop app and on a
headless SDRIAK server. Locally, SmGui wraps Dear ImGui. Headless, the server runs
the selected source's handler to record a `SmGui::DrawList`. The SDRIAK client
validates that list and draws it using its own ImGui context. [SmGui interface](../../core/src/gui/smgui.h)
· [Server menu rendering](../../core/src/server.cpp) · [Client menu handling](../../source_modules/sdriak_server_source/src/sdriak_server_client.cpp)

## Choosing how a control applies

| Operator intent | Module API | Apply behavior |
| --- | --- | --- |
| Adjust a setting that affects a running source | Ordinary SmGui input, checkbox, slider, or combo | Apply immediately. Use `ForceSync()` before a supported widget when the change needs an authoritative menu refresh. |
| Edit a startup field, such as the Mirisdr custom sample rate | `SmGui::StartupEdits` with `InputIntOnPlay`, `InputTextOnPlay`, or `CheckboxOnPlay` | Text and integer drafts become eligible when editing ends. Checkbox drafts become eligible on click. The local module applies them. In a remote menu the client submits them by full SmGui label. |
| Edit a startup setting identified independently of its label | `RecordStartupControl` on the headless path and `SourceHandler::applyStartupControl` | Apply drafts on the same schedule. The server validates the setting by stable ID and replies with a result and the current menu. |
| Run a source action that requires accepted settings, such as Connect | `RecordStartupAction` on the headless path and `SourceHandler::runStartupAction` | Submit changed prerequisites before running the action. The server replies with the outcome of the request. |

Ordinary remote widgets emit a diff keyed by their complete SmGui label, including
any `##` or `###` suffix. Keep that key unique within the menu. A combo diff
carries an option index, so changing the option order can change the meaning of
a queued diff. A synchronized diff runs the menu once to apply it and again to
capture the resulting state. Unsynchronized edits can update the client display
optimistically. The server can invalidate that menu after a rejected edit or
an asynchronous change, and a client with menu-invalidation support then fetches
a fresh snapshot. [Widget implementation](../../core/src/gui/smgui.cpp)
· [Remote session](../../source_modules/sdriak_server_source/src/sdriak_server_session.cpp)

## Runtime model on a headless server

The headless server runs the menu without an ImGui frame. During recording,
SmGui captures widget and layout steps. A widget reports a change when it
applies the incoming diff.

- **Threads.** The network thread runs the menu handler for `GET_UI`,
  `UI_ACTION`, and the typed startup commands. The server tick thread runs
  `serverTick`. Both hold `controlMtx`, which also serializes
  `applyStartupControl` and `runStartupAction` with menu rendering.
- **Two renders per synchronized diff.** The server runs the handler once with
  the diff to apply it, then once more without the diff to record the resulting
  menu. An unsynchronized diff runs only the first pass. A handler must be
  idempotent apart from what the diff itself changes. Do not tie one-shot side
  effects to "the menu was drawn".
- **Disabled widgets reject diffs.** `diffMatches` ignores a diff for a widget
  drawn inside `BeginDisabled` and flags it as rejected. For an unsynchronized
  diff, the server then sends `COMMAND_UI_INVALIDATED` to clients that support
  it, and the client fetches a fresh menu in place of its optimistic display.
- **The client locks inputs during a sync.** While a synchronized action is
  pending, the client draws ordinary inputs, combos, buttons, sliders, and
  checkboxes disabled. Startup fields and actions have a separate client lock
  for Play and pending Connect requests. The server menu can also disable them.

```mermaid
sequenceDiagram
    participant UI as Client menu (UI thread)
    participant W as Session worker
    participant S as Server (network thread, controlMtx)
    participant H as Source menu handler
    UI->>W: diff (label, value, sync?)
    W->>S: UI_ACTION
    alt sync requested
        S->>H: render with diff (apply)
        S->>H: render without diff (record)
        S-->>W: ACK + draw list
        W-->>UI: replace displayed menu
    else no sync
        S->>H: render with diff (apply)
        opt diff hit a disabled widget
            S-->>W: UI_INVALIDATED
            W->>S: GET_UI
            S-->>W: ACK + draw list
            W-->>UI: replace displayed menu
        end
    end
```

## Startup drafts, Play, and Connect

- Text and integer inputs track edits while focused. When editing ends, an
  eligible changed draft can be submitted. Compare the final value with the edit
  baseline because ImGui can report deactivation after Escape restores it.
  A value equal to the committed value produces no update.
- Play submits all remaining startup changes for the selected source, including
  the focused field. Connect submits changes to its declared prerequisites,
  including any prerequisites they depend on. Both wait for each submitted edit
  to be accepted before taking action. Independent fields can apply on blur
  even when another field has a rejected draft.
- Startup integers accept digits only. When the control supplies a range, the
  step buttons stay within it and the client shows a validation message for
  out-of-range typed values. The client checks the range before sending the edit.
- A rejected edit leaves a draft for correction and interrupts the pending Play
  or Connect. Earlier accepted edits remain committed. A successful Connect
  reply means the source started a connection attempt. The usual source state
  and error updates report when that attempt completes or fails.
- Select a different source after stopping playback. The SDRIAK client also
  locks source selection while a Connect request and its edits are pending.

The session worker sends a batch one request at a time and waits for each
acknowledgement before sending the next. Play has the same shape: its startup
edits go out first, and `START` follows only after all of them are accepted.
When a Connect batch finishes, the client releases its batch lock. SpyServer
and RFSpace keep the endpoint fields disabled while the connection attempt
is pending or the receiver is connected.

```mermaid
sequenceDiagram
    participant UI as Client menu (UI thread)
    participant W as Session worker
    participant S as Server
    Note over UI: Port edited, field loses focus
    UI->>W: SET_STARTUP_CONTROL port (blur, ready draft)
    W->>S: SET_STARTUP_CONTROL
    S-->>W: result "" + draw list
    Note over UI: Host edited, Connect pressed while Host has focus
    UI->>W: batch: prerequisites with drafts, then the action
    Note over UI: selector and startup fields locked
    W->>S: SET_STARTUP_CONTROL host
    alt host accepted
        S-->>W: result "" + draw list
        W->>S: RUN_STARTUP_ACTION connect
        S-->>W: result "" (attempt started) or reason + draw list
        opt Connect rejected
            W-->>UI: reason shown below the remote menu
        end
    else host contains a space
        S-->>W: result "Enter a host name or IP address" + draw list
        Note over W: rest of the batch dropped
        W-->>UI: reason shown under Host, draft kept for correction
    end
    Note over UI: Client releases its batch lock
```

[Draft handling](../../core/src/gui/smgui.cpp) · [SDRIAK source menu](../../source_modules/sdriak_server_source/src/main.cpp)
· [Session ordering](../../source_modules/sdriak_server_source/src/sdriak_server_session.cpp)

## Pitfalls for menu handlers

- **No raw `ImGui::` or `style::` calls on the headless path.** A headless
  server has no ImGui context, so these calls crash or record nothing. Issue
  #1630 was a server segfault from `style::beginDisabled` in a source menu.
  Code such as `ImGui::IsItemDeactivatedAfterEdit()` after an SmGui input works
  only in a module that never registers headless. Branch on
  `core::args["server"]` for GUI-only code, or use the `*OnPlay` APIs for
  commit-on-blur behavior.
- **No `ForceSync()` before an ordinary text or number input.** Each keystroke
  would start a synchronized action, and the client disables ordinary inputs
  until the reply arrives, so the field loses focus after one character. Use
  startup drafts or a typed startup control for an endpoint or any other field
  that must apply as a whole value.
- **Capture branch conditions once.** Read state such as `playing` or
  `connected` at the top of the handler and use the same value for each
  `BeginDisabled` and `EndDisabled` pair. If an action inside the handler
  changes that state, a second read produces unbalanced scopes. The client
  then rejects the whole menu as unreadable and disconnects.
- **Keep labels unique and combo options stable.** A diff is keyed by the full
  label. A combo diff carries an index into the option list sent with the menu
  the client last saw.
- **Keep legacy startup labels stable.** A label such as
  `Host###_ip_select_<name>` shows "Host" and gives ImGui a stable local ID.
  Legacy SmGui diffs still use the full string. Typed startup controls carry
  a separate stable ID when the display label needs to change. The rejection
  message under a legacy field uses the part before `##` as the field name.

## Adding a typed startup control or action

1. Define a stable, source-specific ID such as `spyserver.host` or
   `spyserver.connect`. Use 1–64 lowercase ASCII letters, digits, dots,
   underscores, or hyphens. Give it a separate visible label of 1–128 bytes
   containing neither `##` nor NUL. Keep the ID stable when the label changes.
2. Record the current committed value in the headless menu. Use a string,
   integer, or boolean. For a string, set `max` to its allowed byte length
   excluding the terminating NUL, up to 4095 bytes. For an integer, set
   inclusive `min` and `max`, both nonnegative. Declare prerequisites by the
   IDs of other typed startup controls in the same menu. The client orders
   them independently of layout and rejects the menu if a prerequisite is
   missing or a cycle exists. SpyServer Connect depends on Host and Port.
3. Implement `applyStartupControl` or `runStartupAction` on the source handler.
   Check IDs, values, and current source state on the server. An empty result
   means success. Return a specific operator-facing reason on rejection. The
   action handler can receive a stale request, so check the same preconditions
   used to enable the button. The server serializes these callbacks with menu
   rendering under its control mutex.
4. For the local menu, use `StartupEdits` to draw and retain drafts. The
   `*OnPlay` widgets return `false` on this path. The module checks `ready()`
   during the menu frame and validates and applies eligible drafts. Before
   Play or Connect, it validates and applies all remaining drafts the action
   needs, including focused fields. Clear each draft after its value is
   committed. Keep local draft access on the UI thread, including any reads
   or writes from the source start handler.

RTL-TCP shows typed Host, Port, and Raw IQ for Play. SpyServer and RFSpace
record typed endpoint fields and a named Connect action. The Mirisdr custom
rate shows the bounded legacy startup integer path. [Control definitions](../../core/src/signal_path/source_controls.h)
· [Source handler](../../core/src/signal_path/source.h) · [RTL-TCP](../../source_modules/rtl_tcp_source/src/main.cpp)
· [SpyServer](../../source_modules/spyserver_source/src/main.cpp) · [RFSpace](../../source_modules/rfspace_source/src/main.cpp)
· [Mirisdr](../../source_modules/mirisdr_source/src/main.cpp)

## Protocol 2.0 menu records

Use matching client and server builds during 2.0 development. The hello
checks the protocol major version and advertises the minor version and
capabilities. Earlier 2.0 builds can pass hello and reject newer menu records.
The named startup records are part of the current 2.0 format. A server emits
`BOUNDED_STARTUP_INT` when the peer advertises `SERVER_PROTOCOL_CAP_BOUNDED_STARTUP_INT`
and the field supplies a range. Otherwise the server uses `INPUT_INT`.
[Protocol definitions](../../core/src/server_protocol.h) · [Handshake and recording](../../core/src/server.cpp)

| Command | Request payload | Acknowledgement payload |
| --- | --- | --- |
| `COMMAND_GET_UI` | Empty | Current draw list |
| `COMMAND_UI_ACTION` | One byte requesting a reply, then a tagged full SmGui label and tagged value | Updated draw list when requested |
| `COMMAND_SET_STARTUP_CONTROL` | `int32` selected-source index, tagged control ID, tagged string, integer, or boolean value | Tagged result string, then current draw list |
| `COMMAND_RUN_STARTUP_ACTION` | `int32` selected-source index, then tagged action ID | Tagged result string, then current draw list |

A draw list is a sequence of tagged values and widget steps. Each step carries
`forceSync` and `applyOnPlay` bits. `STARTUP_CONTROL` carries ID, current
value, label, min, max, and prerequisites. `STARTUP_ACTION` carries ID, label,
and prerequisites. Prerequisites are packed as NUL-terminated IDs in one
tagged string. An empty result string signals acceptance in a typed reply.
[Record encoding](../../core/src/gui/smgui.cpp) · [Command handling](../../core/src/server.cpp)

`INPUT_TEXT`, `INPUT_INT`, `INPUT_FLOAT`, and `INPUT_DOUBLE` retain a reserved
integer in the input-flags slot. Writers put zero there and remote readers
ignore its value. Calls that draw locally still use their local ImGui flags.
Remote float and double inputs accept a single `f`, `e`, or `g` conversion
(including uppercase), an optional precision from 0 to 12, and an optional
literal suffix such as ` dB`. The suffix may contain neither `%` nor control
characters. [Input recording and validation](../../core/src/gui/smgui.cpp)

The client rejects unreadable menus before drawing them. Keep disabled scopes,
popups, and tables balanced on the recorded path. Headless `BeginPopup` and
`BeginTable` return true so the recorder captures each body and its matching
end step. An unreadable-menu error is distinct from a hello version mismatch.
[Draw-list validation](../../core/src/gui/smgui.cpp) · [Session diagnostics](../../source_modules/sdriak_server_source/src/sdriak_server_session.cpp)

## Verification

On a desktop build, enable `OPT_BUILD_TESTS` and `OPT_BUILD_SDRIAK_SERVER_SOURCE`.
Run the session tests from the build directory (add `-C <config>` for a
multi-config build). The tests exercise focused-field submission, Escape,
edit ordering, and the explicit response to successful and stale Connect requests.
[Session tests](../../source_modules/sdriak_server_source/tests/server_session_tests.cpp)

```sh
ctest --output-on-failure -R '^sdriak_server_session_tests$'
```

The [typed-controls migration TODO](../todo/smgui-typed-controls.md) tracks
receiver checks, Android keyboard behavior, and candidates for stable IDs.
The [UI architecture proposal](../todo/ui-control-and-presentation.md) covers the
broader application control and presentation layers.
