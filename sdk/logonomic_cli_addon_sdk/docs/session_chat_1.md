# session-chat@1

This optional capability provides a live Markdown conversation view and safe
human input for the exact native process already running in a terminal. The
package owns native identity, source ordering, notifications and input admission.
The host owns subscription lifetime, generic record rendering, drafts and delivery
to the active docked or detached presentation. Toggling the presentation does not
restart, replace or load another native conversation.

Chat is independent of conversation-export and session-wake. An export declaration
or a mailbox notification mechanism alone grants no chat authority. Native input
must not use terminal keystrokes, simulated Enter, approval responses or another
conversation process. Native human-input semantics must not blindly inherit
mailbox-only cross-session or agent-outcome policy.

## Negotiation and launch evidence

The sidecar, live handshake and host adoption intersect on `session-chat@1`.
The declaration uses the `environment_names` grammar of launcher-discovery@1.
A negotiated interactive preparation or resume may offer
`"session_chat":{"version":1}`. The package returns one of:

```json
{"session_chat":{"version":1,"available":true,"binding":{"registration_id":"launch-context"}}}
```

```json
{"session_chat":{"version":1,"available":false,"reason":"native_chat_unsupported"}}
```

The binding is an object of at most 16384 canonical JSON bytes. Available evidence
has no reason; unavailable evidence has no binding. Missing, malformed or unknown
optional chat versions leave ordinary launch available. An unsolicited response
never grants chat authority. Resume requires fresh evidence.

The host freezes the final launch environment using this capability's own
allowlist. It retains binding and environment only in the live runtime and package
generation, never public snapshots, history or persisted orchestration state.
Broker diagnostic transcripts redact this native transport authority.

## Operations and exact identity

The public types and strict codecs are in `session_chat.h`. All objects have
closed member sets. Foreign operation names receive `unknown_operation` through
`Invocation_context::reject_unknown_operation`.

`open` carries `subscription_id` (32 lowercase hexadecimal characters) and the
same structural target shape as wake: `session`, `correlation` and `binding`.
`session` contains the admitted native `provider_session_id`, original
`working_directory`, `launcher_argv` and frozen `launch_environment`.
`correlation` contains version 1 and the authenticated `transition_nonce`.
The native ID is nonempty UTF-8 without NUL and at most 256 bytes. Directory,
argv and environment use the established session launch bounds. No identity may
be inferred from terminal text, newest global state or an exported document.

A successful open returns `available:true`, `stream_id` equal to the supplied
subscription ID, and `input_available` plus `input_reason` when unavailable.
A refusal returns only `available:false` and `reason`. Empty initial history is
valid. A native ID and transition must exist before opening; the host must not
force an initial prompt to obtain them. The package verifies ownership, arms
native notifications and then captures the initial state. Identical active opens
are idempotent; reusing the nonce with a different target is refused. Resources
remain under a cleanup guard until the successful result commits. Cancellation
before commit releases them. The known subscription ID permits close even if the
open response is lost.

`observe` carries `stream_id`, `cursor`, `limit` (1–16), and `window_ms:60000`.
The host deadline is 65000 ms. It returns unread pages immediately; otherwise it
blocks for a native notification or cancellation. Expiry returns no changes and
the same cursor **without reading native storage**. A host rearms the blocking
wait immediately, never through an export or receipt polling timer. Only one
observe may be active per stream. Canceling observe cancels its window only.

Every batch has `cursor`, `changes`, `more`, `input_available`, and optionally
`input_reason`. Native readiness changes wake observe independently of transcript
mutation. Readiness is an observed human-transport fact, not a promise that an
unobservable ephemeral draft is empty. The provider rechecks draft, approval and
interruption policy immediately before submit. It must not latch an unavailable
state based on draft changes it cannot observe.

`close` carries `stream_id` and returns an empty object. It idempotently releases
native interests and retained stream state. Native identity changes, including
A→B→A or the same ID with a new transition nonce, revoke the old stream. Process
exit, generation retirement and host shutdown also end it. An old callback cannot
mutate a replacement stream. Closing observation does not revoke an already
dispatched input; its invocation still reports its final outcome once.

`submit` carries `stream_id`, fresh `message_id` (32 lowercase hexadecimal
characters), and nonempty UTF-8 `text` without NUL, at most 49152 bytes. The result
has `disposition`:

| Value | Meaning |
| --- | --- |
| `accepted` | Native input accepted; optional bounded receipt, no reason. |
| `rejected` | No native dispatch; reason required. |
| `unavailable` | No native dispatch; reason required. |
| `uncertain` | Native acceptance cannot be established; reason required. |

Acceptance does not mean model completion. A lost response after dispatch is
uncertain unless non-dispatch can be proved. Neither host nor package automatically
resubmits uncertain input. Each stream retains at most 1024 admitted IDs with
request digests and outcomes. Identical IDs return retained outcomes without
native dispatch; conflicting text is rejected. An in-flight duplicate is uncertain
and never dispatches again. Once the ledger is full, a fresh ID is unavailable
before dispatch. Closing the stream cannot make an old ID eligible again. A new
stream is a distinct scope; the host must never replay previously accepted or
uncertain input into it.

## Records, ordering and replay

Records contain `id`, `role`, `phase`, `kind`, `label` and Markdown `text`.
IDs and `after_id` are at most 256 bytes, roles 64, labels 1024. Phases are
`unknown`, `final`, `commentary`; kinds are `text`, `reasoning`, `tool_call`,
`tool_result`, `attachment`. Text chunks are at most 16384 bytes and always end on
a UTF-8 boundary. Encoded batches, including escaping and metadata, are at most
98304 bytes, leaving space for the owner transport's double JSON encoding.

Changes are `reset`, `upsert` (full record plus `after_id`, empty means start),
`append_text` (record `id` and exact suffix), and `remove` (`id`). Initial state
starts with reset and is paged. Long records are upserted with an initial chunk
then appended. Replacing or reordering a record is explicit and preserves native
order. The host must not guess native branch or duplicate rules.

Only nonempty transcript pages advance the opaque cursor. Retrying an
unacknowledged input cursor returns exactly the same page and output cursor.
Sending that output cursor acknowledges the page. Empty expiry or readiness-only
responses never enter replay state or advance the transcript cursor. A wrong or
cross-stream cursor is refused. Unseen changes coalesce into the latest canonical
native state rather than growing an unbounded update journal.

## Shared helpers and provider responsibilities

`Session_chat_channel` retains a complete canonical record vector and reconciles
it with the exposed state. It bounds each native and exposed vector to 16384
records and 8 MiB of text and string metadata, one unacknowledged wire page, and
the finite submission ledger. Every intermediate exposed state is checked before
retaining or publishing a change, including when newer native revisions coalesce
before earlier shrink deltas are exposed. Overflow or invalid native records
requires an explicit `session_chat_resync_required` failure; the host closes the
stream. Reopening the presentation obtains a fresh reset snapshot. No unseen
state is silently dropped. `invalidate(reason)` reports
an ordinary source failure and disables input. A native event may call
`notify_source_changed`; the refresh callback then runs during observe. It never
runs on expiry. Its short cancellation predicate wait is not native acquisition.

`session_chat_records` maps a provider's normalized native `Conversation_message`
blocks to stable generic records. It does not read an export file. Providers own
native parsing, branch selection, duplicate handling, and IDs.

The opt-in `logonomic_cli_addon_sdk::filesystem_observer` component also supplies
`Session_chat_jsonl_source`. It uses the maintained filesystem observation service,
arms exact-file and parent interests before capturing a frozen initial length,
and retains notifications arriving during capture. Only an actual event permits
`read_pending`; idle calls perform no I/O. It tracks native file identity, complete
JSONL rows, the byte offset and incomplete tail. On actual source changes it
verifies the full retained prefix with SHA-256 before decoding appended rows.
Verification reads are proportional to retained bytes; only suffix decoding and
delivery are incremental. Idle waits and companion-only readiness events perform
no transcript reads. Replacement, truncation, a changed retained prefix or lost
native detail resets the provider projection and rebuilds. It bounds a native
source to 64 MiB and a row to 8 MiB. Close releases
the service subscription. Provider-specific formats and ownership rules stay in
the package. Sources with native message/part notifications can publish directly
without this filesystem component.
