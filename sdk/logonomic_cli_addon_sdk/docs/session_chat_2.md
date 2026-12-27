# session-chat@2

The optional `session-chat` capability presents and operates on a selected live
conversation owned by the provider add-in. Native provider events and operations
supply the content and authority. Conversation export and filesystem transcripts
do not supply interactive chat authority. The common add-on schema is unchanged;
a host or add-in that does not understand this capability version leaves chat
unavailable without disabling ordinary launch.

## Launch and explicit selection

Launch preparation offers `"session_chat":{"version":2}`. The provider returns
an availability result and, when available, a private `binding` object. The host
retains that binding with its launch runtime and package generation. It is not
exposed to the renderer or copied from exported conversation data.

`list` receives the prepared target, a provider cursor and a limit of at most 32.
Its candidates are live conversations in that same native launch runtime. They
are not entries from an on-disk conversation catalog. A list result contains
`available`, and either `reason` or `candidates`, `cursor` and `more`. Each
candidate carries opaque `id` and `title`. A continuation cursor is not selection
authority.

`open` receives the same target, a fresh lowercase hexadecimal 128-bit
`subscription_id` and the explicitly selected `conversation_id`. The provider
validates and subscribes to that live conversation before acquiring its initial
history. A vanished conversation is unavailable; open must never cold-load a
stored session to satisfy selection. An available result echoes both identities,
provides `title`, `features` and native composer readiness. The subscription nonce
is the stream ID, including when close overtakes open.

The target's provider-session ID and transition correlation are launch hints and
may be empty. Terminal focus, navigation and attention do not retarget an opened
stream. Runtime replacement, provider transport loss, package-generation loss,
presentation revocation and native conversation closure revoke its authority.
The host uses runtime ID, native generation and durable session ID for its source
identity; the provider owns the immutable native conversation binding.

## Content and native history

`Session_chat_record` is one ordered native content block. `id` is the stable
block ID; `message_id` groups blocks; `turn_id` identifies a native turn when one
exists. Role, phase, kind, state, revision, label and text remain explicit.
Kinds are text, markdown, reasoning, tool_call, tool_result, image, audio, video,
file and widget. States are in_progress, completed, failed and cancelled.
Native arguments, structured tool outputs and metadata remain typed JSON in
`data`. A value larger than the inline bound uses `data_resource`, whose bytes
encode the complete data object. Resource-backed media uses `resource`.

A widget descriptor contains an opaque widget ID, its originating tool-call ID,
an immutable resource reference and structured data. The provider retains the
originating server, environment, session and account authority privately. Widget
data uses `tool_input`, `tool_result`, `metadata`, `csp`, `permissions`,
`action_names` and `capabilities` where the native protocol supplies them.

`observe` takes stream ID, cursor, a limit from 1 through 16 and the fixed
60,000 ms event window. Its deadline is 65,000 ms. It returns one bounded page:

- `reset` retires the previous projection and its request, resource and widget authority.
- `upsert` carries a record and `after_id`; empty predecessor inserts at the beginning.
- `append_text` carries block ID, revision and a nonempty UTF-8 text chunk.
- `remove` carries a block ID. The ID may return with an `upsert`, with
  revisions of its own. While a block is there, its revision never falls.
- `request_upsert` carries a native pending request.
- `request_remove` carries a resolved or withdrawn native request ID.

Only one observe is active. The channel retains one outstanding nonempty page;
repeating its input cursor returns that exact page, and the next cursor
acknowledges it. Empty responses preserve the cursor and are never replay state.
Unseen native updates coalesce, but an exposed page never changes. Expiring an
idle event window performs no native acquisition. Deferred refresh handlers run
only after a provider's actual native event.

`more` describes queued projection changes. `history_complete` separately states
that native initial acquisition and delivery have finished. `history_coverage`
is `complete` or `retained_window`; the latter explicitly identifies native
history limits. A temporarily empty native delta queue does not mean history is
complete. Features and native composer readiness accompany every page.

## Native requests and structured answers

A pending request has stable native `id`, `revision`, `kind`, optional associated
message/block IDs, title, prompt, `data` or `data_resource`, and independent
response availability. Native answers in the terminal resolve the same request
and remove its rich-chat authority. Reintroducing a withdrawn or reset request
ID requires a newer revision; the channel retains the request identities of the
stream to prevent stale authority from reviving. An approval does not inherit authority from
a transcript, and unrelated terminal attention does not block this selected
conversation's composer.

The shared data conventions are:

| Kind | Data | Response object |
|---|---|---|
| approval | `decisions:[{id,label,value}]`, optional native `detail` | `{decision:<selected native value>}` |
| form | `schema`, optional `ui_schema`, `initial_value` | Typed object matching the schema |
| choice | `questions:[{id,label,prompt,multiple,options:[{label,value,description}]}]` | `{answers:{<question id>:<scalar or array>}}` |
| url | `url` | Only a response supported by that native request |

A form with a scalar root explicitly declares `response_wrapper:"value"`; its
answer is `{value:<typed scalar>}`. Resource-backed data has exactly the same
shape as inline data. Providers advertise only response paths they can execute
through the actual native interface.

`respond` names stream, operation ID, native request ID and exact revision.
`kind` is `answer` with a structured `response` object, or `cancel` with an empty
object. Cancellation is a native pending-request decision; it is not a turn
interrupt operation. Answers are never converted to ordinary prompt text.

## Composer and feature availability

`submit` carries stream ID, operation ID and ordered `inputs`. Text input contains
`kind:"text"` and `text`. Image, audio and file inputs contain `kind`, `path` and
`mime_type`. Paths originate from the host's native attachment selection. A
widget or embedded page cannot turn an arbitrary path into an approved attachment.
The provider maps supported inputs to native semantics without manufacturing a
second provider session. With [session-chat-note@2](session_chat_note_2.md) the
host can add a note of its own for the model.

Features are `{id,available}` or `{id,available:false,reason}`. Absent IDs are
unavailable. The vocabulary distinguishes rendering from native input:

- Rendering: text, markdown, reasoning, tools, image, audio, video, file.
- Composer: input_text, input_image, input_audio, input_file.
- Native requests: approval, form, choice, url.
- Resource and app operations: resources, widgets.

A provider may render a file while lacking a generic file-input operation. The
host and renderer use the input-specific capabilities for attachment choices.
Native readiness can disable the composer independently of pending-request
response readiness.

A provider that takes no message while it works on an answer says so with the
`input_reason` `native_turn_busy`, and refuses a submission that crosses with the
beginning of a turn with the same reason. The host may then keep messages of the
person and submit them, each under an ID of its own, once input is available
again. With another reason the host cannot know when that will be. When an
answer fails, its `failed` record is there before input is available again, so
that the host knows of it before it submits the next message. That input is not
available is there before the records that change with it, since a finished step
alone looks like the end of an answer.

The provider reports `native_turn_busy` before it confirms the message that
began the turn. A host can then show without a gap that the program works, and
gives it no second message in between. A provider that takes a message into the
running answer leaves input available; with
[session-chat-activity@1](session_chat_activity_1.md) it says that it works.
With [session-chat-interrupt@1](session_chat_interrupt_1.md) the host can end an
answer.

## Resources and widget actions

Resources are opaque immutable `{id,version,mime_type,byte_length}` references.
Neither host nor renderer interprets their IDs as a path or arbitrary URL.
`read_resource` supplies stream, resource ID, version, byte offset and a maximum
of 32,768 raw bytes. An available reply repeats the reference, offset and EOF,
with exact binary content encoded as standard padded `bytes_base64`. Empty
nonfinal chunks, mismatched versions, oversize chunks and invalid extents fail.

The shared channel registers immutable bytes or a bounded immutable reader.
Resource IDs cannot be rebound, including after reset. Reset, invalidation and
close revoke reads; an outstanding read that completes after revocation is
unavailable. A resource has at most 64 MiB. A stream has any number of them.

`app_action` carries stream and operation IDs, originating message, record,
widget and tool-call IDs, the exact widget `resource_id` and `resource_version`,
native action `name` and typed `arguments`. The channel
checks that the widget is live in that exact block. The provider resolves its
private native origin and retains native permission and app-tool policy. The
caller cannot choose a server, environment or account. Native app output remains
structured `data` or `data_resource`; tool errors remain native structured
results, not fabricated successful text messages.

## Mutation lifetime and bounded replay

All mutations of a stream share one finite ledger of 1,024 operation IDs.
The digest covers operation kind and the complete canonical request, including
stream and target identity. Reusing an ID with different content is rejected;
an identical completed request replays its retained outcome. An identical
in-flight request returns uncertain without another native dispatch. A full
ledger refuses new IDs before dispatch. The same pending request cannot acquire
a second in-flight response under another operation ID.

All mutation results distinguish accepted, rejected, unavailable and uncertain.
Accepted results may include a native receipt and structured output. An
unconfirmed native outcome remains uncertain. Neither host nor renderer retries
it automatically under a new ID. Closing a view prevents new mutations and
cancels observation, but does not relabel an already admitted mutation or address
its completion to a later selection.

A conversation has no bound: the channel retains the content blocks and pending
requests that its provider holds, and a view receives them page by page. Inline
text chunks and structured metadata are bounded to 16 KiB, and every encoded
page to 96 KiB. A submitted message, an answer to a request and the arguments of
an app action have no bound of their own: the frame that carries them bounds
them, as the [core protocol](core_protocol.md) describes. An adapter built with
an SDK that bounded them to 48 KiB refuses a longer one before its provider sees
it.

A change that contradicts the content before it, or that no page can carry,
reports explicit resynchronization; content is not silently truncated to fit.
Reopening requires a fresh stream and new native authority.

## Private native bridge utility

`Session_chat_native_bridge` is optional adapter-side infrastructure for a
provider-owned live integration. Its `Registration` callback receives the prepared
target and invocation context and returns an optional absolute registration-file
path. The provider owns creation, authentication, lifetime and native operations
of that endpoint. The utility does not discover providers, create an endpoint,
choose a native conversation, cold-load a session or read a transcript. Finite
conversation export and ordinary filesystem lifecycle observation keep their
separate purposes.

The registration is a regular, non-symlink file of at most 2,048 bytes. Its JSON
contains `version:1`, an integer loopback TCP `port` from 1 through 65,535, a
64-character lowercase hexadecimal `token` and a 32-character lowercase
hexadecimal `instance_id`. Each open captures these values plus the prepared
target's `provider_session_id` and `transition_nonce`. Later changes to the
registration file or terminal selection cannot retarget an existing subscription.
An identical open is idempotent; another target or conversation under the same
subscription is a conflict. Closed subscription identities cannot be reused.

The private transport is newline-delimited UTF-8 JSON. A request, a reply and an
event are as long as what they carry. Each request carries
`version:2`, the captured token/instance/session/transition fields, `operation`
and an object `payload`. This private version is distinct from registration-file
version 1 and does not change the core add-on protocol. Operation names map as
follows:

| Private operation | Payload and result |
| --- | --- |
| `chat-list` | Native cursor and limit; `{result:<v2 list result>}` |
| `chat-open` | Stream ID and explicitly selected conversation ID; first reply `{result:<v2 open result>}`, then the held event stream |
| `chat-submit` | Complete existing v2 submit request; native mutation result |
| `chat-interrupt` | [Interrupt request](session_chat_interrupt_1.md) with stream and operation IDs, returning a native mutation result |
| `chat-respond` | Complete existing v2 pending-request response; native mutation result |
| `chat-app-action` | Complete existing v2 widget action; native mutation result |
| `chat-resource` | Complete existing v2 bounded read request; `{result:<v2 resource read result>}` |

The native open must echo the requested stream and conversation IDs. Its socket
then belongs to that view. Event frames start at `sequence:1` and increase by
exactly one; each carries a `changes` array, with optional `reset`, `resources`
and `state`. Resources use the existing immutable reference shape. Changes use
the public v2 upsert/append/remove/request-upsert/request-remove shapes, except
that native upserts may contain a complete text block. The utility hands the
changes to `Session_chat_channel`, which produces the public 16 KiB text
chunks and 96 KiB pages. Native reset is the frame's boolean flag, not an inline
reset change.

`state` carries the existing features, input readiness/reason, history completion
and coverage fields; public cursor, changes and backlog values belong to the
channel. Native pending-request withdrawal must arrive as `request_remove`,
including when the terminal answers first. Resource IDs remain retired after a
reset; re-registering an old identity fails closed. Sequence gaps, duplicate
sequence values, malformed frames and watch EOF invalidate the selected stream
and its pending requests, resources and widget actions. They do not trigger
reconnection or history polling.

Mutation replies are `{result:<v2 mutation result>,resources?:[<references>]}`.
An accepted resource-backed result registers its declared references before
returning; future bounded reads use the original captured endpoint. The shared
channel supplies the same operation ledger and pending-request claim rules as
other native integrations. A connect failure before any request byte is written
is unavailable. A missing or invalid receipt after a write is uncertain. An
explicit native accepted/rejected/unavailable/uncertain result retains its exact
meaning and an identical retry replays it without another native dispatch.

An already confirmed native acceptance stays accepted if its view closes or
resets during the request. Result resources from that old generation are not
installed into the new view. An accepted receipt with an invalid current output
resource retires the view's authority while preserving the known native outcome;
it must not manufacture uncertainty about an action the provider confirmed.
Outstanding resource reads become unavailable after authority revocation.

Non-watch exchanges have a finite 60-second transport deadline and observe
invocation cancellation. Cancelling an open releases its held socket; closing a
stream also interrupts an outstanding open or watch. Cancelling after mutation
bytes have been written leaves the unconfirmed outcome uncertain. Cancelling an
ordinary public observe ends that invocation; closing the stream is the separate
operation that retires the native view.

`logonomic_cli_addon_session_chat_native_bridge_tests` exercises the actual
utility against a deterministic authenticated loopback endpoint. It covers
selection/endpoint capture, full typed records and requests, bounded binary
resources, ordered changes, reset/withdrawal, strict source loss, ledger/claim
interleavings, known and uncertain outcomes, and socket cleanup. It is a
native-protocol stand-in fixture; it does not establish compatibility with a
stock provider executable. Provider-native fixtures and installed-package/native
execution remain separate evidence.

### Native JavaScript endpoint

`runtime/session_chat_native_endpoint.mjs` is the provider-neutral server side
for native JavaScript extension runtimes. It runs inside the existing native
process; it is not a model runtime or a history reader. Packages select its
managed destination with the optional
`logonomic_cli_addon_add_package(... SESSION_CHAT_ASSET
assets/session_chat_native_endpoint.mjs)` argument. A provider-specific nested
asset directory is also supported, including dotted directory names such as
`com.github.copilot`. Directory components contain letters, digits, underscores
and hyphens, with optional dots between nonempty groups of those characters.
Absolute paths, empty components and dot segments are refused. The package index
seals the SDK-owned file with the rest of the package, and providers declare that
path in managed assets.

`start_native_chat_endpoint({registration_file,list,open})` creates one private
loopback registration. `list(payload,authority)` returns the v2 list result.
`open(payload,authority,emit,signal)` returns a view with `result`, `close`, and
the supported `submit`, `respond`, `app_action`, `read_resource` callbacks.
The provider selects and captures its own native conversation before returning
an available view. `authority` contains the host's provider session ID and
transition nonce. The endpoint requires that same authority on every later
view command; the provider also checks native activation identity.

For [session-chat-interrupt@1](session_chat_interrupt_1.md), supply an
`interrupt` callback on views that can end an answer and keep the conversation
open. When no answer is running, return `unavailable` with `native_turn_idle`.
On a view without this callback the endpoint returns `unavailable` with
`native_chat_operation_unavailable`.

Mutation callbacks receive `(payload,{signal,dispatched})`. Call `dispatched()`
immediately before the native mutation, after native target/request validation
and any input acquisition. A throw after that boundary is uncertain. Only a native
acknowledgment can establish acceptance. A void API or a request disappearing
does not establish an accepted receipt. A native operation that outlives the
60-second transport deadline continues occupying its finite pending slot until
it settles; a late explicit receipt is retained for identical retries. Closing
a view detaches its observer without stopping native work.

`Native_chat_projection` compares provider-owned ordered records and pending
requests. `publish(records,requests,state)` emits ordered changes and advances
request revisions, including after withdrawal. `data(record,value)` moves
structured values larger than 16 KiB into an opaque JSON resource.
`resource(bytes,mime_type)` captures immutable bytes;
`read_resource(payload)` supplies the bounded public reader. Call `reset()`
before remapping native resources for a new view generation. Reset clears old
resource authority and issues new IDs; it does not refresh native history.
`fail(reason)` retires the projection; `close()` detaches it without a native
stop operation.

Providers that own distinct request revisions or resource generations can use
`native_chat_record_changes(records,previous_records,previous_order)` directly.
It returns copied `records` as a map, their `order`, and only the record upserts
or text appends. The caller admits unique record identities and retains removal,
request, resource and stream-state publication.
Predecessors are indexed once per update. Unmoved records with only an added
text suffix use `append_text` up to 16 KiB of UTF-8; other changes retain an
ordered upsert and advance the record revision.

`native_error_sentence(texts)` picks what a person reads of an error, as
`tool-confinement@2` asks for: the sentence of the first text that has one. It
reads the usual JSON bodies of providers and leaves out dumps of data and what
an address has besides its host and path.

The server bounds concurrent sockets to 256, live views to 128, retained stream
identities to 4,096, operations to 1,024 per view and pending operations to 32
per view. A resource has at most 64 MiB. Overflow fails explicitly.

Registration is an atomic private-file replacement with fresh random instance
credentials. An inherited process marker prevents a descendant native CLI from
claiming its parent's launch binding. There is no persistent owner lock to
survive an abrupt extension-process exit. A native loader's legitimate
replacement gets fresh endpoint authority; already captured connections cannot
reconnect to that replacement. Closing a registration removes only the
instance's own file.

When Node.js is available, the standalone SDK registers
`tests/session_chat_native_endpoint_tests.mjs` as
`logonomic_cli_addon_session_chat_native_endpoint_tests`. It exercises the
shipped module's protocol, optional interruption, replay, captured authority,
opaque resources, reset, descendant ownership, late native acceptance and
loader replacement. Provider package gates can register this test with their
provider prefix. Test-only helpers in
`tests/support/native_chat_{client.mjs,host.cpp}` let native-event fixtures cross
the actual packaged adapter and SDK host protocol. These tests are separate
from stock-runtime and desktop-renderer qualification.
