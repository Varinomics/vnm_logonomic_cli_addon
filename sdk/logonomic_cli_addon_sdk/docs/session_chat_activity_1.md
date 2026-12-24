# session-chat-activity@1

`session-chat-activity@1` lets the host of a live conversation show that the
program works on an answer. The host needs it for a program that takes messages
all the time. A program that takes none during a turn already says so with the
`input_reason` `native_turn_busy` of [session-chat@2](session_chat_2.md), and its
package does not declare this capability.

The sidecar payload is `{}` and the capability has no operations of its own.
The pair is live only beside `session-chat@2` in the same generation.

## Members

The host asks for the activity with one more member of `open`, and only while
the pair is live:

```json
{"activity": true}
```

Every batch of `observe` for that stream then has one more member. Without the
request no batch has it, so that a host of `session-chat@2` alone reads what it
knows.

```json
{"working": true}
```

## What the provider guarantees

- `working` is true from the beginning of a turn to its end, also while the
  model is silent between two records, and also for a turn that the conversation
  had when it was opened.
- It is false after a turn that failed or was interrupted.
- It follows what the program reports about its turns. The provider does not
  derive it from records, a clock or the terminal's text.
- It says nothing about input. `input_available` keeps its meaning.
