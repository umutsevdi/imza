# Imza

**A terminal coding agent that keeps you in the loop.**

Agents write code faster than you can read it. Imza speeds up development
without leaving you behind. Plan it together, build it together, review it
together.

> Imza is a native C++ application. It stays small without doing less.

**~20 MB binary · ~5-8 MB RAM at startup · ~20-40 MB during typical agentic
work[^1]**

https://github.com/user-attachments/assets/52c239c4-972f-42de-892c-9feab2d76bbb

Download the [latest release](https://github.com/umutsevdi/imza/releases/latest).

Browse the [wiki](https://github.com/umutsevdi/imza/wiki) or the
[website](https://imza.run/).

## Why Imza?

Existing coding agents make development faster, but the developer gradually
stops reading the code. Plans, summaries, and tool output start replacing
direct interaction with the implementation, and you fall behind on how the
codebase is changing.

Imza keeps you inside that loop with three explicit modes:

- **Plan: build a flawless spec, together.** The agent investigates the
repository, understands the problem, and designs the change without modifying
files. The codebase stays read-only, and the outcome is a plan document: a
Markdown spec with a required skeleton that lives beside the conversation
instead of getting lost in it. Every revision is kept. You can pin notes to
any part of the document and send them back to the agent as one revise
request, iterating until the plan says exactly what you intend.

- **Build: watch the work happen, not a summary.** The agent implements the
plan using edits, commands, subagents, and programmatic tool execution, and
streams every change as a diff the moment it is written. The approved plan
stays with the agent as the reference for the work.

- **Review: read one diff, not a hundred files.** The whole change lands in a
code review tool. Add findings manually or with the agent's help, then send
them back into another planning pass as a new revision of the plan.

This makes review part of the development loop rather than only a final
checkpoint:

**Plan → Build → Review → Plan → Build**

Every file the agent writes stays visible, and you decide what the next
iteration does.

![imza-layout](./screenshots/layout.png)

## Highlights

* Plan → Build → Review workflow built around a co-editable plan document,
with review findings fed back into planning as revisions
* Interactive diffs, AI-assisted code review, and Git staging, commits, and
pushes from the sidebar
* Sandboxed Lua tool execution: fewer model round trips, less context overhead
* Scoped filesystem, shell, and web permission controls, with domain allow/deny
rules and quarantined downloads
* Editor integration over the Agent Client Protocol (ACP) for Zed, JetBrains,
Neovim, and other ACP clients
* Full MCP support
* Sidechat for asking questions without disrupting the main agent's work
* `/undo` reverts the last file change the agent made, one file per press
* Bring-your-own-model support, OS keychain credential storage, and
first-launch import from OpenCode or Codex
* Native terminal UI (no Electron, no JavaScript runtime) with a unified
`/settings` modal
* Up to eight concurrent research or build subagents
* Persistent sessions, transcripts, and automatic context compaction
* Overridable prompts: replace any built-in prompt fragment with your own
  Markdown in a `prompts/` directory
* `@path` file and `$skill` skill attachments, plus image and PDF reading
* Session and lifetime token, context, and cost usage insight (`/usage`)
* Headless execution for scripts, CI, and development tooling
* Terminal notifications when an attended agent finishes or needs input

[Features and roadmap in the wiki](https://github.com/umutsevdi/imza/wiki/13_Features-and-Roadmap)

## Bring Your Own Model

Imza supports OpenAI-compatible endpoints and the Anthropic Messages API,
including locally hosted OpenAI-compatible models.

Use your own API credentials, a subscription-backed connection where supported,
or a model running locally.

## Headless Mode

Run Imza non-interactively from scripts, CI jobs, or other development tools.

Use `--ask` for a one-shot, read-only query or `--exec` for a one-shot
task that can modify files.

Grant only the directories, commands, and domains required by the task:

```sh
imza --exec "build the project and summarize the changes" \
  --allow-dir ../shared-assets \
  --allow-cmd "git status" "cmake --build" \
  --allow-domain docs.rs
```

`--allow-dir` grants access beneath the specified directory.

A quoted `--allow-cmd` value such as `"git status"` grants only that
command/subcommand pair. Providing only the program name grants access to all
of its subcommands for the current session.

`--allow-domain`, `--allow-mcp`, and `--allow-skill` pre-approve web domains,
MCP servers, and skills the same way, and `--web` sets the web access mode
(`no_protection`, `relaxed`, `strict`, or `off`). Pass `--output-json <path>`
for a machine-readable result in scripts and CI.

## Composable Tool Execution

Instead of requiring a separate model round trip for every read, search, edit,
or command, Imza has the model write sandboxed Lua scripts where reads, edits,
searches, and shell commands compose into one operation.

The model works in bulk and discards data it doesn't need before it reaches
your context. Filtering files, gathering context, and coordinated edits all
cost fewer round trips.

These operations still go through Imza's permission and mutation tracking
systems, so shell execution, filesystem access, and resulting code changes
remain observable.

Imza's own development sessions run on this approach; see the measured effect
on tool output and context size in
[the analysis](https://github.com/umutsevdi/imza/discussions/1).

## Installation

On macOS, install with Homebrew:

```sh
brew install umutsevdi/imza/imza
```

Pre-built packages for Linux and Windows are available from the
[latest release](https://github.com/umutsevdi/imza/releases/latest).

> Downloaded macOS packages are currently unsigned. On first launch,
> right-click the application and select Open to allow it through Gatekeeper.

Run `imza` after installation. On first launch, Imza opens Settings to
configure a provider (or offers to import existing connections from OpenCode or
Codex), and `/model` selects the active model.

Type `/` in the chat input to browse the available commands, or open
`/settings` to manage preferences, permissions, connections, MCP servers,
skills, and subagents.

> Installed builds check for new releases and notify you when one is available.
> Run `imza --update` to install the latest version.

### Building from Source

See the
[build and installation guide](https://github.com/umutsevdi/imza/wiki/01_Installation#building-from-source)
for dependencies, CMake configuration, packaging, and platform-specific
instructions.

---

[^1]: Memory use may increase with conversation history, loaded skills, and
Tree-sitter languages used in Review mode.
