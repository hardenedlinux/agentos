# AgentOS

**Let the LLM think. Don't let it hold the keys.**

AgentOS is a self-hosted daemon for running AI agents on Linux. Models plan and
make judgement calls. Ordinary programs do the work, each one in its own kernel
sandbox. A C++23 core sits between the two and decides what is allowed to run.

- **One binary.** No Docker, no Redis, no Postgres, no Python framework. State lives in SQLite.
- **An agent is a folder.** Markdown for judgement, a small program for action.
- **Sandboxed by the kernel.** Landlock, seccomp and cgroup v2, without root.
- **Any language.** Workers are Python, Guile Scheme or a native executable. JSON in, JSON out.
- **The right model for every step.** A cheap one for drafts, a strong one for review, none at all for arithmetic. Mix Anthropic, DeepSeek and any HTTPS endpoint that speaks the OpenAI chat API in one pipeline.

Built by [HardenedLinux](https://github.com/hardenedlinux). We do Linux security
for a living, and this is how we think agents should run.

[Build an agent](#build-an-agent-in-five-minutes) ·
[A model per step](#pick-a-model-for-every-step) ·
[How it works](#how-it-works) ·
[Security model](#security-model) ·
[Status](#status)

---

## Why another agent runtime?

Most agent stacks are a `while` loop around a chat API, with your shell, your
files and your tokens in the same process. That makes a great demo. It is a bad
thing to leave running overnight.

AgentOS splits the job in two:

| | **Adviser** | **Worker** |
|---|---|---|
| What it is | A prompt: `skill.md` plus a manifest | A program: `worker.py`, `worker.scm` or a binary |
| Good at | Planning, language, judgement | Arithmetic, parsing, I/O, API calls |
| Can touch your system | No. It only returns text | Only what its sandbox grants |
| When it is wrong | The core rejects the plan, or asks for a repair | The step fails, with a log |

Plans are **linear**: a list of steps, with no graphs and no hidden loops. You
can read a plan, replay it in your head, and see exactly which step broke.

---

## Build an agent in five minutes

Language models are good at reading "dinner was 184.50, four of us, 18% tip".
They are less good at making the cents add up. So the model reads, and code
does the maths.

### 1. Build AgentOS

You need Linux 6.7 or newer (for Landlock network rules) on x86_64 or aarch64.
On Ubuntu 24.04:

```bash
sudo apt install git cmake ninja-build build-essential gcc-14 g++-14 perl \
                 autoconf automake libtool pkg-config gperf python3

git clone https://github.com/hardenedlinux/agentos && cd agentos
CC=gcc-14 CXX=g++-14 ./scripts/build.sh
```

The first build downloads and compiles every dependency, so give it a few
minutes. The result is `./build/agentos`.

### 2. Start the daemon

```bash
mkdir -p ~/.agentos
cat > ~/.agentos/config.toml <<'TOML'
[llm]
base_url = "https://api.deepseek.com"   # scheme + host only
model    = "deepseek-flash"
TOML

./build/agentos key generate --role admin   # the local CLI picks this up by itself
export AGENTOS_LLM_API_KEY=...              # your provider's key
./build/agentos run
```

### 3. Write the agent

In another terminal, in the same directory, create this folder:

```
split-bill/
├── suite.toml
├── advisers/split-bill/
│   ├── manifest.toml
│   └── skill.md
└── workers/split-bill-calc/
    ├── manifest.json
    └── worker.py
```

`split-bill/suite.toml` names the package:

```toml
[meta]
id      = "split-bill"
version = "1.0.0"
```

`split-bill/advisers/split-bill/manifest.toml` describes the Adviser:

```toml
[meta]
id          = "split-bill"
version     = "1.0.0"
description = "Splits a shared bill described in plain language"
domains     = ["bill", "split", "tip"]

[capabilities]
allowed_advisers = []
```

`split-bill/advisers/split-bill/skill.md` is the prompt:

```markdown
# Split Bill

Read the bill in the goal and produce a plan with exactly one step:
a worker step that calls `bill.split`, with needs_forge set to false.

Extract `total`, `people` and `tip_percent` from the text.
If no tip is mentioned, use 0. Never calculate anything yourself.
```

`split-bill/workers/split-bill-calc/manifest.json` declares what the Worker does
and what it needs. This one needs nothing:

```json
{
  "id": "split-bill-calc",
  "version": "1.0.0",
  "capabilities": [
    {
      "method": "bill.split",
      "description": "Split a bill so that the shares add up to the cent",
      "input_schema": {
        "total":       {"type": "number",  "required": true, "description": "Bill before tip"},
        "people":      {"type": "integer", "required": true, "description": "Number of people"},
        "tip_percent": {"type": "number",  "required": true, "description": "Tip in percent, 0 if none"}
      }
    }
  ],
  "requires": {"network": false, "fs_read": [], "fs_write": []}
}
```

`split-bill/workers/split-bill-calc/worker.py` does the work. It reads JSON from
stdin and writes `result.json`. There is no SDK to import:

```python
import json, os, sys
from decimal import Decimal, ROUND_HALF_UP

task = json.load(sys.stdin)
total = Decimal(str(task["total"]))
tip = Decimal(str(task["tip_percent"]))
people = int(task["people"])

cents = int((total * (100 + tip)).quantize(Decimal(1), ROUND_HALF_UP))
base, extra = divmod(cents, people)
shares = [(base + (i < extra)) / 100 for i in range(people)]

with open(os.path.join(os.environ["AGENTOS_RUN_DIR"], "result.json"), "w") as f:
    json.dump({"status": "ok", "result": {"total": cents / 100, "shares": shares}}, f)
```

### 4. Run it

```bash
./build/agentos suite install --path ./split-bill
./build/agentos job submit --strict-ability split-bill \
    --goal "Dinner was 184.50, four of us, 18% tip"
./build/agentos job status <job_id>
```

For that bill the Worker returns a total of 217.71, split as 54.43, 54.43, 54.43
and 54.42. `--strict-ability` means "run exactly this agent or fail", so nothing
gets improvised.

That's the whole model. To build a bigger agent, add Workers and Advisers to the
folder.

---

## Pick a model for every step

Most frameworks have you pick one model and pay its price for everything. In
AgentOS, each Adviser can have its own model, provider and API key. A
translation pipeline might look like this:

| Step | Runs on | Why |
|---|---|---|
| Split the document | Worker, no model | Parsing is not a language problem |
| Translate | `deepseek-flash` | High volume, low price |
| Review the translation | `claude-opus-5-5` | Judgement is worth paying for |
| Put the file back together | Worker, no model | It has to be exact |

Choosing is a `config.toml` next to the Adviser's `skill.md`:

```toml
[llm]
model       = "claude-opus-5-5"
base_url    = "https://api.anthropic.com"
api_key_env = "AGENTOS_KEY_ANTHROPIC"   # the variable's name, not the key
```

Export that variable before you start the daemon. Keep the `AGENTOS_` prefix:
the daemon removes those variables from every Worker's environment, so no Worker
sees the key.

Anything you leave out comes from the `[llm]` section in `~/.agentos/config.toml`,
so an Adviser without this file just uses your default. The file is read on every
call. Edit the installed copy in `~/.agentos/advisers/<id>/` and the next step
uses the new model, with no restart and no code change.

If a Worker rejects an Adviser's output, the model that wrote it also repairs it.

---

## How it works

```
  CLI / your app
        │  JSON-RPC 2.0 over a local ZeroMQ socket, with access keys
        ▼
┌───────────────────────── agentos (one process) ─────────────────────────┐
│  Gateway ──▶ Master ──▶ Orchestrator ──▶ Dispatcher                     │
│              picks an    checks the plan,  forks each Worker            │
│              Adviser     runs each step    into its sandbox             │
│                                                                         │
│  SQLite: jobs, steps, users, keys, assets, memory, credentials          │
└──────────┬───────────────────────────────────────────┬──────────────────┘
           │ HTTPS                                     │ stdin / result.json
           ▼                                           ▼
      LLM provider                          Worker (Landlock + seccomp)
       (Advisers)                           Python · Guile · native binary
```

1. You submit a **goal**. Name an agent, or let Master pick one by domain.
2. The Adviser returns a **plan** as JSON.
3. The core **validates** the plan. A bad one is rejected before any step runs.
4. Steps run in order. A step can be a Worker, or another Adviser when the work
   needs judgement. Later steps can use earlier results.
5. If a Worker rejects something an Adviser wrote, the model gets the error and
   **repairs that output**, up to three times, without rerunning the whole job.

Steps are stored in SQLite, and the daemon picks unfinished jobs back up when it
restarts.

### Also in the box

- **Suites.** Package Advisers and Workers together. Installation is all or nothing: a failure restores the previous version.
- **Multi-user.** Every job, asset and credential has an owner. Access keys come in `admin`, `operator`, `readonly` and `service` roles.
- **Assets.** Attach files to a job. Storage is content-addressed, so identical files are stored once.
- **Images.** Hand an attached image to an Adviser step, if your model can read it.
- **Memory.** Facts about a user, and long-lived notes about a subject such as a book or a product.
- **Token accounting.** `job status` shows time and tokens for each step.

---

## Security model

Assume the model will be wrong, or will be talked into something by a web page.
The question is what happens next.

Every Worker the daemon dispatches for a job step goes through this before it
executes:

| Layer | What it does |
|---|---|
| **Landlock: files** | Reads are limited to system programs and libraries, AgentOS's own Worker and skill files, the job's workspace, and declared paths. Writes are limited to the job's workspace and declared paths. Your home directory is not on the list. |
| **Landlock: network** | All TCP connect and bind is denied by default. A networked Worker gets only the ports it lists. |
| **seccomp** | A syscall allowlist. Anything else kills the process. |
| **Capabilities** | All dropped, with `no_new_privs` set. |
| **cgroup v2** | Memory, process and CPU limits. Leftover child processes are killed with the Worker. |
| **File descriptors** | Everything the daemon had open is closed, except the Worker's own channels. |

If Landlock or seccomp cannot be applied, the Worker does not start.

**Network access takes two keys.** The Worker's manifest has to ask for it, and
an operator has to approve it on the machine:

```bash
./build/agentos suite approve my-suite network
```

There is no RPC for that approval, so a compromised client cannot grant it. GPU
access works the same way.

**Credentials stay out of prompts.** Third-party tokens are encrypted in a vault
and handed to a Worker on a private file descriptor, never through the model,
the command line or an environment variable. A Worker gets them only if its
manifest asks (`requires.credentials`) and an operator has granted it, which
can be done when the Suite is installed:

```bash
./build/agentos suite install --path ./my-suite --approve network,credentials
./build/agentos suite approve my-suite credentials     # later, or again
./build/agentos suite grants my-suite                   # what is still pending
```

That writes the same grant as the admin-only `cred.grant` JSON-RPC method;
`suite unapprove my-suite credentials` withdraws it.

**Identity is not up for discussion.** The user a Worker acts for comes from the
job record. If a model invents a `user_id` in its plan, the core drops it.

cgroup limits need a delegated cgroup. `scripts/agentos.service` sets that up for
systemd. To get the same thing from a shell:

```bash
systemd-run --user --scope -p Delegate=yes ./build/agentos run
```

---

## Forge: agents that write their own tools (experimental)

When a plan needs a capability nobody has written, Forge can create it. One
Adviser writes the Worker, another reviews it and can test it, and a fixed policy
in C++ has the last word: generated Workers may not declare network or exec
access, whatever the reviewer says. If it still fails after three attempts, it
goes to a human with `agentos review list`.

Forge is off until you give it a model of its own:

```bash
export AGENTOS_ADVISER_API_KEY=...
export AGENTOS_ADVISER_BASE_URL=https://api.deepseek.com
export AGENTOS_ADVISER_MODEL=deepseek-flash
```

Review runs use the same Landlock, seccomp and capability sandbox as any other
Worker, and generated code starts with an almost empty environment. cgroup limits
do not cover review runs yet, so keep Forge on a development machine for now.

---

## Talk to it from your own app

The CLI is a thin client. Anything that can open a ZeroMQ `DEALER` socket can do
the same over `~/.agentos/run/agentos.sock`:

```json
{
  "jsonrpc": "2.0",
  "id": "1",
  "key": "ak_...",
  "method": "job.submit",
  "params": {
    "type": "oneshot",
    "user_id": "0",
    "strict_ability_name": "split-bill",
    "goal": "Lunch was 62.40 for three, no tip"
  }
}
```

For day-to-day use, start with `agentos --help`. The main command groups are
`job`, `suite`, `worker`, `adviser`, `asset`, `user`, `key`, `review` and `forge`.

---

## Status

AgentOS is early, moving quickly, and already running real multi-step
pipelines. Expect breaking changes.

| | |
|---|---|
| **Works today** | Planning, Worker and Adviser steps, a model per Adviser, output repair, Suites, sandboxing, multi-user access, assets, memory |
| **Experimental** | Forge |
| **Not there yet** | Hardware TPM backends for the vault. The current backend keeps its key in a file on disk, so protect `~/.agentos` accordingly |
| **Not planned** | Graph and loop orchestration inside a pipeline. Put complex control flow in a Worker, where you can test it |

---

## Development

```bash
./scripts/build.sh --debug    # debug build
./scripts/build.sh --asan     # AddressSanitizer build, in build-asan/
./scripts/build.sh --clean    # rebuild AgentOS, keep compiled dependencies
./scripts/test.sh             # build and run the unit tests
./scripts/verify_static.sh ./build/agentos
```

| Path | Contents |
|---|---|
| `src/core/` | Daemon: gateway, master, orchestrator, dispatcher, sandbox, forge, vault |
| `src/cli/` | Command-line client and entry point |
| `src/include/agentos/` | Headers |
| `advisers/` | Example Adviser package |
| `tests/` | GoogleTest suite |
| `deps/` | Pinned third-party dependencies, built from source |

`libstdc++`, OpenSSL, ZeroMQ, SQLite, libseccomp and the rest are linked
statically. Only glibc stays dynamic, so build on the oldest distribution you
plan to deploy to.

To publish a release, set the version in `src/include/agentos/version.h`, push,
then push the matching tag. GitHub Actions builds the binary on Ubuntu 24.04,
runs the tests and publishes it with its `SHA256SUMS`:

```bash
git tag v0.0.2 && git push origin v0.0.2
```

Bug reports and strange ideas are both welcome in
[Issues](https://github.com/hardenedlinux/agentos/issues). If you build an agent
with it, we'd like to see it.

## License

[GPL-3.0-or-later](LICENSE). Copyright (C) 2026 HardenedLinux community.
