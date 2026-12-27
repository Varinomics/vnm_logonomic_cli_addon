# session-chat-note@2

`session-chat-note@2` lets the host of a live conversation tell the model
something with a person's next message. An application whose user confirms or
rejects what the AI proposed needs this: the AI learns of the outcome when the
conversation goes on, and the person's message stays what the person wrote.

The sidecar payload is `{}` and the capability has no operations of its own.
The pair is live only beside `session-chat@2` in the same generation. A package
declares it when the program has a way of its own to receive such a text. It
does not declare it when the note could only become part of the message or
would be lost.

## Request member

`submit` takes one more member:

```json
{
  "stream_id": "0123456789abcdef0123456789abcdef",
  "operation_id": "fedcba9876543210fedcba9876543210",
  "inputs": [{"kind": "text", "text": "And the next one?"}],
  "note": "Proposal 3 was confirmed, changed to 09:20."
}
```

`note` is nonempty UTF-8 text without NUL. Like the input text it must fit
in the negotiated request frame. A live conversation may carry a chronology
of speech and playback alongside the person's words, so there is no separate
size limit on the note. If the combined request exceeds the provider's own
transport limit, it rejects the whole request. Neither side shortens the note.

The host sends it only while the pair is live and tells its application when
it is unavailable. It never puts the text into `inputs` instead.

## What the provider guarantees

- The model receives the note together with the inputs, in the same turn.
- The note is delivered exactly when the inputs are. A submit that is
  `rejected` or `unavailable` delivered neither, and the host may send the note
  again with another message. After `uncertain` nobody knows, as for the inputs.
- The note alone starts no turn.
- No `Session_chat_record` presents it, neither live nor in the history of the
  conversation. Where the program's own terminal shows it, it is not shown as
  the person's words.

The program stores the note with its conversation, like everything the model
has received.
