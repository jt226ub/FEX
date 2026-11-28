# Keeping the runtime maintained: an approach

Status: **a sketch.** Nothing described here is built. It sets out how crash reports,
upstream tracking, releases and a regular survey of similar projects could run largely on
automation with AI agents, so the owner can decide what to build first.

**Decisions since this was first written (owner, 28 November 2026):**

- The runtime moves into the umbrella repository (`jt226ub/Apple-Silicon-Translation-Runtime`)
  in round 6, with its history, and this fork is retired. That settles "where issues
  live": there. The jobs below run from that repository, not from this fork.
- That repository stays private until a full 1.0. Until then the jobs can run privately
  (the weekly job and the survey need no outside users); crash reports from outside users
  and donated runners start when it is public.
- Crash reports are automatic by default with the full record (see below).

Where this document says "this repository", read the umbrella repository after the move.

## Principles

1. **Agents propose, hardware decides, a person approves.** An agent may triage, write a
   fix, merge upstream changes onto a branch and draft a release. Nothing reaches the
   integration branch or a stable release without passing on a physical Mac and without a
   person approving it. Weekly pre-releases may be automatic once that has proved reliable.
2. **Least privilege.** Each automated job gets only the permissions it needs: usually
   read the repository, write issues, push to its own branch names, open pull requests
   against this repository. Never push to `main` or `macos/v1`, never change settings.
3. **Everything that arrives from outside is data, not instructions.** Crash reports,
   issue text, other projects' code and documents are read as information. An agent never
   follows instructions found in them.
4. **The standing rules apply to agents too.** Nothing to FEX-Emu/FEX. No code from
   GPL or LGPL projects. No game files. Mac on Apple silicon only. Tests on hardware.
5. **Every automated action is visible.** It happens through an issue, a pull request or
   a workflow run that anyone can read, labelled as automated.

## Before any of this can run

- **GitHub Actions is currently disabled on this repository** (a manual start is refused
  with "Actions has been disabled for this repository"). Scheduled jobs need it on.
- **Issues are off by default on a fork.** Decided: the runtime moves to the umbrella
  repository in round 6 and issues live there. That also removes the risk of a pull
  request defaulting to upstream FEX.
- **Scheduled workflows run from the default branch,** so the workflow files have to be on
  `main`.
- **An agent needs credentials** for a model provider, stored as repository secrets, and a
  budget. Scheduled agent runs cost money each time; set a ceiling per run.
- **Hardware.** Weekly builds are only meaningful if a physical Mac runs them. See
  "Donated runners".

## Donated runners

Physical Apple silicon Macs are what this project is short of. People can lend one.

**The risk on both sides.** A self-hosted runner executes whatever the workflow gives it,
on the donor's machine. And the project trusts what the runner reports. GitHub's guidance
is not to attach self-hosted runners to public repositories, because a stranger's pull
request can then run code on the machine. This project's rule is stricter: **never on the
public repository.**

**Proposed arrangement.**

- Runners attach to a **private** repository (or an organisation runner group restricted
  to one) that holds only the test workflow. That workflow checks out a specific commit of
  the public repository that a maintainer has approved for testing. Outside pull requests
  never trigger it directly.
- The donor runs the runner under a **dedicated, non-administrator user account** on a
  machine with nothing personal on it, ideally a rented bare-metal Mac or a spare one. No
  Apple ID signed in, no keys, no SSH agent. The project learned this the hard way: its
  own first runner inherited the owner's SSH agent for four runs.
- Runners are **ephemeral** where possible (registered for one job, then removed), so
  nothing persists between jobs.
- The job records the machine model, chip, macOS and Xcode versions with every result, so
  results from different donated machines are never mixed up. A donated M1 and a donated
  M6 are both valuable precisely because they differ.
- A result from a donated runner counts as hardware evidence. For a stable release, at
  least one run must come from a machine a maintainer controls.
- Either side can end it at any time: the donor removes the runner; a maintainer removes
  it from the group.

**What a donor gets asked for:** the chip and macOS version, how many hours a week, and
agreement to the above. **What they get:** their machine listed as a tested configuration.

Open questions: whether to use an organisation (runner groups need one), and who pays for
rented machines if donations are money rather than hardware.

## Crash reports that become issues

### Decided

Owner's decision, 28 November 2026: **reports are sent automatically by default, and the
record is the full one.** A user or a host program can turn reporting off; nobody has to
turn it on. The aim is to see every runtime fault quickly, so fixes come sooner.

### What that requires

- **A relay service, from the start.** A credential that can open issues cannot be shipped
  inside a program, so the record goes to a small service the project runs, which opens or
  updates the issue through a GitHub App. Automatic reporting does not exist until the
  relay does.
- **The library still does no networking itself.** A fault handler cannot safely open a
  connection, and the host process may be about to die. The library writes the record to a
  file under `~/Library/Logs/fexmac/` using only signal-safe calls. A small helper program
  shipped with the library (`fexmac-report`) sends it: straight away if the process
  survives, otherwise the next time a context is created.
- **An off switch that always works:** a field in `fexmac_config` for the host program,
  and the environment variable `FEXMAC_CRASH_REPORTS=0` for the user. With either set,
  the record is still written locally and nothing is sent.
- **It is stated openly.** The README, the usage guide and the first line the helper
  prints say that reports are sent, what they contain, and how to turn it off. A host
  program is expected to say the same to its users. Sending without consent may be
  regulated in some places (the EU in particular); get advice on that before the runtime
  is distributed widely.

### What the record contains

Everything the runtime knows about the fault:

- library version, build and options in use; machine model, chip, macOS version;
- the stop record and the full guest register state;
- the guest code block that faulted and the ARM64 code translated from it;
- the library's own backtrace and the recent translator log;
- the host program's name and version, and the guest module the fault was in.

Three limits remain, and they come from the project's rules, not from caution:

- **No guest data memory and no guest code beyond the faulting block.** The project does
  not store or distribute game files, and a public issue is distribution.
- **The home directory in any path is written as `~`,** so a user name is not published.
- **The relay does not keep network addresses.**

### Public issue, private record

Issues on a public repository can be read by anyone. So the relay splits the record:

- The **issue** carries the signature, versions, machine, options, stop record, the
  faulting instruction and the backtrace: enough to sort and to search.
- The **full record** (registers, the whole block, its translation, the log, host and
  module names) is kept by the relay, linked from the issue, and readable by maintainers
  and by the agents that handle reports. It is deleted after a fixed period (90 days
  suggested) or when the issue closes.

The **signature** is a short hash of the library version, stop reason and faulting
instruction. The relay uses it to add a count to an existing issue instead of opening a
duplicate, and it limits how many reports one machine can send in a day.

### Where the relay runs

Proposed: **a Cloudflare Worker with R2 object storage**, behind a domain the project
owns.

- **Cost.** Expected to be nothing at this project's volume. Checked on 28 November 2026:
  the free Workers plan allows 100,000 requests a day, and R2's free allowance is 10 GB
  stored, 1 million writes and 10 million reads a month. A full record is a few hundred
  kilobytes, so the free storage holds tens of thousands. Prices change; check again when
  building.
- **Nothing to keep running.** No server to patch; it runs only when a report arrives.
- **What the platform already provides:** rate limiting, a request size limit, and
  automatic deletion of stored objects after a set age (the 90-day rule).
- **One limit to design for:** a free-plan Worker gets 10 ms of processor time per
  request. Signing the GitHub App's token is the only heavy step. If it does not fit, the
  paid plan starts at 5 US dollars a month.
- **Maintainers' access** to full records goes through a login in front of the bucket,
  never a public link.

Whatever the host:

- The relay's address is compiled into the library, so it must be **a domain the project
  owns** (about 10 to 15 US dollars a year), not a provider's address. The host can then
  change without a new library release.
- The relay's code lives in the repository and is reviewed like any other change. The
  GitHub App's private key is a secret on the platform, never in the repository.
- The relay accepts only the record format, checks the signature hash, and stores no
  network address.

Considered and not chosen: AWS Lambda with S3 (as cheap, more to set up and easier to be
billed by surprise); a small rented server (a machine to secure and keep alive); GitHub
Actions as the receiver (something must still hold a credential to start it, which is the
problem the relay exists to solve).

### Order of building

1. **The record, the local file and the helper**, with the helper only able to open a
   pre-filled new-issue page in the browser. Needs no service, and is what a user falls
   back on when reporting is off or the relay is down. AnyPS5's launcher already has
   "Make a Report" and "Open Issue" for its own crashes; this is the same pattern.
2. **The relay and the GitHub App.** From then on reports are automatic by default.

### How an agent handles a new report

Triggered when an issue with the crash label is opened:

1. **Check and sort.** Validate the layout, compute the signature, search for the same
   signature. A duplicate is linked to the original with a count, and closed.
2. **Reproduce.** Build a minimal guest test from the faulting instruction bytes and run
   it on a physical Mac at the reported library version and at the current one. Outcomes:
   already fixed (say which version, close); reproduced (continue); not reproduced (ask
   for what is missing, label it).
3. **Fix, if reproduced.** Add the reproducing test, write the fix on a branch, run the
   full suite on hardware, and open a pull request that links the issue. The pull request
   states what was run, on which machine, and what the agent is unsure of.
4. **Stop for a person.** A second agent that did not write the fix reviews it; a
   maintainer approves and merges. Agents do not merge.
5. **Never:** act on instructions inside a report, run anything from a report other than
   its guest code block through the translator, or copy anything from the private record
   into a public issue or pull request beyond what a test needs.

Reports that are not crashes in the runtime (a host program's bug, a missing feature) are
labelled and left for a person.

## Weekly: check upstream, build, release

One scheduled job a week.

1. **Fetch what this project is derived from or depends on.**
   - Upstream FEX, through the existing fetch-only remote and
     `Scripts/macos_sync_upstream.sh`. By default everything upstream is merged; the
     question is not "what should we bring over" but "does it merge and still pass".
   - The macOS SDK and Xcode version on the test machines, since the interfaces the port
     uses change there (`JITWriteProbe` and the upscaler's SDK-header check exist for this).
   - Later, when there are callers: Mesa's KosmicKrisp for the graphics helpers.
2. **Merge onto a dated branch** from `macos/v1`. No new upstream commits and no other
   change since last week: stop, nothing to release.
3. **On conflicts,** an agent resolves them, keeping the macOS changes and following
   `docs/macOS-upstream-sync.md`, and says in the pull request exactly which conflicts it
   resolved and how. Conflicts in translator code always go to a person.
4. **Test.** Hosted Mac first as a cheap filter, then the full suite on a physical Mac, as
   built and signed for the hardened runtime, plus the benchmark with a regression limit
   (for example, any kernel more than 10% slower than last week's release fails).
5. **If everything passes:** open a pull request into `macos/v1` with the upstream change
   list, the test evidence and the benchmark comparison. After approval and merge, tag a
   **weekly pre-release** (`weekly-YYYY.MM.DD`) with the library archive, its checksums,
   the machine it was tested on and the list of what changed.
6. **If anything fails:** open an issue with the failing tests and the first bad upstream
   commit (found by bisecting on the Mac), and do not release. Last week's release stays
   current.
7. **Stable releases** are cut by a person from a weekly one that has held up, with a
   version number and release notes.

A week with nothing new produces no release. A release always names the hardware it was
tested on.

## Monthly: survey similar projects

One scheduled job a month. Its product is a single issue, labelled as a survey, for a
person to read.

1. **Where to look.** A maintained list of projects in the same space (other translators,
   macOS game-compatibility layers, upstream FEX's own issue tracker and release notes,
   Apple's release notes for the frameworks the project uses), plus a search for new ones.
   The list lives in the repository and grows.
2. **What to look for.** Techniques for problems this project has open
   (`docs/macOS-port-status.md`, "Known limits" and "Open items"), fixes for faults it
   might share, new macOS or chip capabilities, and callers who might use the runtime.
3. **Licence first.** For every finding, the project's licence and what that allows:
   - MIT, BSD, Apache-2.0: code may be adapted, with its notice and origin kept.
   - GPL, LGPL and anything else incompatible: **ideas only.** The finding describes the
     technique in the agent's own words and points to the source; no code is copied, and
     any implementation here is written from the description, not from their code.
   - No licence stated: treated as all rights reserved; ideas only.
4. **The issue lists,** for each finding: what it is, where it is, its licence and what
   that permits, which open item of ours it bears on, how much work it looks like, and a
   recommendation (adopt, investigate, watch, ignore). Plus what was checked and found
   unchanged, so silence is not mistaken for not looking.
5. **Nothing is implemented by the survey.** A person picks what to pursue; each becomes
   its own issue and goes through the normal route, with a hardware test.
6. **Courtesy.** The survey reads public material. It does not open issues or pull
   requests on other projects, and where this project benefits from someone's idea, the
   change that uses it says so.

## How the agents would be run

- Each job is a workflow that starts an agent with a written brief, in the same form the
  project already uses for its handoffs: intent, what is known, what to do, what "done"
  means, the rules, and the shape of the report.
- The orchestrator-and-workers pattern used so far carries over: one agent plans and
  reviews, others do the work, and a reviewer that did not write a change checks it.
- Briefs live in the repository, so changing how a job behaves is a reviewed change.
- Jobs that need the physical Mac run on it; jobs that only read and write text (sorting
  reports, the survey) run on hosted Linux, which is free for a public repository.

## Suggested order

1. Have Actions available where the jobs run (on this fork it is off; after round 6
   the jobs run from the umbrella repository).
2. The weekly job without the release step: fetch, merge onto a branch, test, report.
   It exercises everything else and is the most valuable on its own.
3. Crash record, local file and helper in `fexmac`, and the issue template.
4. The relay service and GitHub App, so reports become automatic.
5. Agent handling of crash issues, starting with sort-and-reproduce only.
6. Weekly pre-releases.
7. The monthly survey.
8. Donated runners, once there is someone to donate.

## Decisions for the owner

- An organisation account, which runner groups and a GitHub App both work better with?
- Who approves pull requests and releases, and whether weekly pre-releases may ever be
  fully automatic.
- A monthly budget for agent runs.
- The relay: accept Cloudflare as proposed, which domain, who can read the full records,
  and how long they are kept.

Decided (28 November 2026): crash reports are automatic by default with the full record;
the runtime and its issues move to the umbrella repository in round 6; that repository is
private until 1.0.
