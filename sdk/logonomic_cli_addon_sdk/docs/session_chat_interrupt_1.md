# session-chat-interrupt@1

`session-chat-interrupt@1` lets the host of a live conversation end the answer
that the program is giving. The conversation goes on, and the next message is
answered at once. An application that talks with its user needs this: what a
person says into an answer has to reach the model without waiting for the rest
of it.

The sidecar payload is `{}`. The pair is live only beside `session-chat@2` in
the same generation and adds one operation to it. A package declares it when the
program has a way of its own to end an answer and keep the conversation. It does
not declare it when the program or the conversation would have to be ended.

## Operation

`interrupt` carries the stream ID and an operation ID of the same ledger as
`submit`:

```json
{
  "stream_id": "0123456789abcdef0123456789abcdef",
  "operation_id": "fedcba9876543210fedcba9876543210"
}
```

The answer is a mutation result as described in
[session-chat@2](session_chat_2.md). `accepted` says that the program ends the
answer. It does not wait for that. Without an answer that could be ended the
result is `unavailable` with the reason `native_turn_idle`.

## What the provider guarantees

- The end shows as that of any other answer: with `input_available`, or with
  `working` where [session-chat-activity@1](session_chat_activity_1.md) reports
  it. Everything that remains of the answer is there before.
- What the program had begun and did not finish has the state `cancelled`. The
  end is no error of the answer and leaves no `failed` record.
- The next message starts an answer of its own. The program does not go on with
  the ended one.
- A message that the program had taken into the running answer and has not shown
  before its end gets no answer. The host may submit it again.
- In a conversation with [tool-confinement@2](tool_confinement_2.md) a call of
  one of the host's tools that has begun is finished first. Its result is shown
  and the program keeps it, so that the model knows in the next answer what the
  tool has done. No further call begins. In any other conversation the program
  ends its tools as it does when a person interrupts it in the terminal.
