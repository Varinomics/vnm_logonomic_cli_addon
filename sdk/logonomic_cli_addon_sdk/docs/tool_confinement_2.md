# tool-confinement@2

`tool-confinement@2` lets a launch-preparation@3 `prepare` start a program that
can use exactly the tools of one MCP server the host names. An application that
offers its own actions to an AI needs this: whatever a person's configuration
of the same program allows, the program started for the application has no
shell, no file access, no web access and no tool of another server.

The knowledge of how a program is confined belongs to its package: only the
package knows the program's settings, their precedence and which of its versions
honour them. The host knows the tools. The sign-in and the model are those that
the person has set up in the program itself, so nobody has to enter them in the
host. The sidecar payload is `{}` and the capability has no operations of its
own. The pair is live only beside `launch-preparation@3` in the same generation.

## Request member

The host adds the member only when the pair is live. It starts no program for
which the pair is not live. The program inherits no environment variables but
those of the operating system and those for a proxy and its certificates;
others reach it only from the launcher, from the host's own settings for this
launch, and when the package asks for them, see `environment_names` below. A
person's variables could configure the program in ways that its package does not
know. `launch_environment` of the request shows the package the variables of the
person's environment that its sidecar names, so that it finds the profile.

```json
{
  "tool_confinement": {
    "version": 2,
    "private_directory": "/home/zoe/.local/share/workshop/assistant/org.example.cli/program",
    "conversation_directory": "/home/zoe/.local/share/workshop/conversations/4f1c/program",
    "run_directory": "/home/zoe/.local/share/workshop/conversations/4f1c/run/program",
    "continue_conversation": false,
    "server": {
      "name": "workshop",
      "command": ["/opt/workshop/vnm_control_mcp"],
      "tools": ["find_parts", "propose_order"]
    }
  }
}
```

- `private_directory` is a directory the host owns for this package and keeps
  between launches. What the program needs to start again lives below it, such
  as an installation.
- `conversation_directory` is another one, for one conversation. What the program
  needs to go on with the conversation lives below it, and no sign-in and no key.
  The host decides how long it keeps the conversation, and deletes the directory
  with it when the program has ended.
- `run_directory` is for this launch alone, and empty. Everything else that the
  program records while it runs lives below it: settings, logs, temporary files.
  The host deletes it when the program has ended, and what a crash left at the
  latest before it starts the next program for this conversation. Of a link in it
  the host deletes the link and not what it points to.
- `continue_conversation` says whether the program goes on with a conversation.
  Otherwise the directory is empty, and the program begins a new one in it. See
  "An earlier conversation".
- `server.command` starts the MCP server on standard input and output. The
  server finds its application through the environment of the program, which
  the program passes on.
- `server.tools` are the tools the program may use, and all it may use.

`title_instruction` of the request is the whole instruction of the confined
assistant and replaces the program's own.

## An earlier conversation

With `continue_conversation` the `conversation_directory` is the one of an
earlier launch by the same package, which may have ended in any way and at any
time before. The program goes on with the conversation it finds there, and the
model knows what was said and what the tools returned. The host names the
profile of the earlier launch again. Everything else of the request can differ
from then, and the request of now applies: the confinement is the same as for a
new conversation.

The host keeps the text of the conversation itself, so that a person can read it
without the program. For every confined program the history of `session-chat@2`
is therefore what belongs to this launch, and nothing of an earlier one. It stays
whole when the program shortens the conversation for its model.

A call of a tool that belongs to the history is not made again. One that had no
result when the program ended stays without a result.

A program can have rules of its own for old conversations, such as one that
deletes them after some time, or a question before it opens a long one. The
package sees to it that the host alone decides when a conversation is deleted,
and that nothing waits for an answer in a terminal that nobody sees.

When the conversation is not there, or the program does not take it up, the
package gives `conversation_unavailable`, as the reason of a refusal or from
`list` of `session-chat@2`. It never begins another conversation instead.

## Finding a program

A host that starts programs only confined says so when it looks for them. While
the pair is live it adds `"tool_confinement": {"version": 2}` to the `discover`
request of `launcher-discovery@1`. The package then proposes only programs whose
start it would try to confine, and none when it finds no such program, even
where it would propose another one to a host without the member. As for any
host it proposes the program once for each profile of the person that is signed
in, with the variables that select it. Whether a program can in fact be confined
is known only when it is prepared.

## The person's sign-in and model

The program uses the sign-in of the profile that the launcher selects, and the
model that the program would use if the person started it with that profile. Of
the rest of the person's setup nothing takes effect: no hooks, MCP servers,
plug-ins, agents, permissions, instructions or memories.

The package changes nothing in the profile. The program itself may renew its
sign-in there, as it always does, so that the person's other sessions keep
theirs. A package makes no copy of a sign-in that can be renewed: some
providers accept every renewal once.

A sign-in or a model can depend on a variable of the person's environment, such
as one that holds the key of a server of their own. The package names these in
its answer. Their values are not part of any record.

## What the package promises

```json
{
  "tool_confinement": {
    "version": 2,
    "enforced": true,
    "reason": "",
    "tool_names": ["workshop_find_parts", "workshop_propose_order"],
    "environment_names": ["WORKSHOP_SERVER_KEY"]
  }
}
```

in the success patch says of the prepared launch, beside
`disposition.prepared: true`:

- the program itself refuses every tool but `server.tools`, its built-in ones,
  those of its own and other plug-ins and servers, and those of its subagents
  included; an instruction to the model is not a refusal;
- it runs `server.tools` without asking for approval, since the application
  asks the person itself where that is needed;
- it gives the model every result of `server.tools` whole. The server bounds
  them. Where a program takes its limit from the server alone, such as Claude
  Code from `anthropic/maxResultSizeChars`, the server announces it;
- no configuration outside the three directories applies but the person's sign-in
  and model: not one of the working directory, not one named by an inherited
  environment variable. Settings an administrator of the machine enforces are
  outside this promise;
- it talks to no model provider but those of the person's own choice, does not
  update itself, and downloads nothing that the conversation does not need;
- it writes nothing about a conversation outside `conversation_directory` and
  `run_directory`, the person's profile included.

`tool_names` gives for each of `server.tools`, in that order, the `label` of
its records in the program's conversation. A program adds a prefix of its own to
the names of tools; with this the host recognizes its tools and can show a
person words instead.

`environment_names` are at most 32 names of variables. The host passes on those
that are set in the person's environment. `set` and `unset` of the patch apply
after them.

The host of a confined program need not be one that receives lifecycle events.
Where the launch asks for `session-chat@2` as well, the chat works without
`LOGONOMIC_PROVIDER_HELPERS_DIR` and a session capability in the program's
environment.

A package determines whether it can promise this by the program and version it
verified, not by hope: a program it could not identify is not confined.

## Refusal

`"enforced": false` with a reason and without any names, beside
`disposition.prepared: false`, prepares nothing and says why:

| Reason | Meaning |
| --- | --- |
| `tool_confinement_unavailable` | this program cannot be confined |
| `tool_confinement_capability_missing` | this version of the program lacks something that its confinement needs, and another version can have it |
| `tool_confinement_launcher_refused` | the command has arguments that would change the configuration |
| `sign_in_required` | the person is not signed in to the program with this profile |
| `conversation_unavailable` | the earlier conversation that the program should go on with is not there |

Some programs say only while they run what they made of their settings. Their
package compares that with `server.tools` before it offers a conversation. When
the program would allow more, `list` of `session-chat@2` gives
`tool_confinement_unavailable`, and the host ends the program.

Nobody can sign in to a confined program, since nobody sees its terminal. When
it finds no sign-in, cannot renew it, or the provider refuses it,
`session-chat@2` takes no more input and gives `sign_in_required` as
`input_reason`. The person signs in with the program itself and the host starts
it again. A program that would use a model without any sign-in although the
person has chosen none counts as not signed in as well.

Any other error that ends an answer, for example of a model that the provider
does not know, leaves the input available, since the next message can succeed.
Nobody sees the program's terminal, so the package puts a record into the
conversation, after what there is of the answer: `role` is `system`, `kind` is
`text` and `state` is `failed`. The text is the provider's sentence that says
what is wrong, else the program's, else the program's short name of the error.
It holds no dump of an answer, nothing of the request, and of an address only
its host and path. While the program repeats an attempt by itself there is no
such record.

Some programs report every use of a tool. Their package compares the reports
with `server.tools`, since a later version of the program could have a tool
that its settings did not switch off. When another tool was used, the package
ends the program, `session-chat@2` takes no more input and gives
`tool_confinement_violated` as `input_reason`, and the host ends the
conversation. This is a second guard and no replacement for the promises above:
the use has begun when it is reported.

`validate_tool_confinement_acknowledgment` holds the host's rules. A missing
answer is `tool_confinement_unacknowledged`. The host reports every refusal and
starts nothing: there is no fallback to an unconfined launch.

A malformed request member is `frame_violation`, a malformed answer
`launch_patch_invalid`. A package that cannot read the record's version fails
the request instead of leaving the member out.
