# Contributing

This is an independent macOS (Apple silicon) translation runtime built on a port of the
FEX core. It is not the upstream FEX-Emu/FEX project and is not affiliated with it.

Three rules shape everything else.

## 1. Features are general, never specific to one caller

The runtime exists to be used by many projects. So:

- **Anything a caller needs is added in a form every caller can use.** It goes through
  the public C interface (`Source/Embedding/include/fexmac.h`), is documented in
  `docs/macOS-embedding-interface.md`, and is described in terms of x86-64 and macOS, not
  in terms of a particular console, game or project.
- **No code path may depend on who is calling.** No game names, title IDs, per-project
  switches or behaviour keyed on the host program. If one program needs different
  behaviour, that is an option any program can set, with a stated meaning.
- **The proof is caller-neutral.** A feature's test is a small guest program or host
  test in this repository. "It makes project X work" is a reason to want a feature, not
  evidence that it is right.
- **Mac on Apple silicon only.** No iOS, Android or Intel Mac branches. Use the method
  macOS provides; a workaround is kept only when no native method exists, with a comment
  saying why.

If you are integrating the runtime into a project and something is missing, open an
issue describing what your project needs to do in general terms, before writing code.

## 2. Everything is backed by a test on physical hardware

- **Every behaviour change comes with a test** that runs on a physical Apple silicon Mac
  and would fail without the change. Show that it fails first.
- **GitHub's hosted Macs do not count as proof.** They are virtual machines: they do not
  enforce write protection on translated code, their graphics support is partial, and
  they have hidden real faults in this project before. They are useful as a first check.
- **State where a result came from.** Machine model, chip, macOS version, and whether the
  program was signed for the hardened runtime. "Passes" with no machine named is not a
  result.
- **Nothing is called working that has only compiled,** or that passed a test which could
  not have failed.
- A change that cannot yet be tested on hardware (support for a chip feature nobody has,
  for example) may be merged behind an option that is off by default, marked plainly as
  never executed.

The tests and how to run them are listed in `docs/macOS-port-status.md`.

### If you do not have the hardware

Say so in your pull request. A maintainer or a donated runner will run it. Do not claim
hardware results you did not obtain.

### Donating a test machine

Physical Macs are the scarce resource. If you can lend one (your own, or a rented
bare-metal Mac), it can run the project's tests as a self-hosted runner. Because a runner
executes project code on your machine, and its results are trusted by the project, the
arrangement has conditions on both sides. See
`docs/macOS-maintenance-automation.md`, "Donated runners", and open an issue to offer one.
Do not register a runner yourself against this public repository.

## 3. Nothing goes to upstream FEX from here

This project uses AI-assisted development. Upstream FEX does not accept AI-assisted
contributions. Therefore:

- **Never submit anything from this repository to FEX-Emu/FEX:** no pull request, issue
  or patch.
- Pull requests are opened against this repository only. GitHub defaults a fork's pull
  requests to the parent repository, so **set the base repository explicitly.**
- If you want to contribute to FEX itself, do that at FEX-Emu/FEX, under their rules,
  with work that did not come from here.

AI-assisted contributions are welcome here. Say that a change was AI-assisted, and hold
it to the same standard as any other: you are responsible for what you submit, and the
hardware test is what decides.

## Licences and other people's work

- This port keeps upstream FEX's licence (MIT) and copyright notices. Do not remove them.
- **Do not copy code from projects under GPL, LGPL or any licence that is not compatible
  with MIT.** Reading such a project to understand a technique is fine; say in the pull
  request what you read. Code from MIT, BSD or Apache-2.0 projects may be used with its
  notice kept and its origin stated.
- **No game files, firmware, keys or leaked builds,** in the repository, in issues or in
  test data. Test programs are built from source in this repository. A bug report
  includes at most the few guest instructions involved.

## How a change gets in

1. Open an issue first for anything beyond a small fix.
2. Branch from `macos/v1` (the integration branch) as `macos/wp-<short-name>`. Do not
   target `main`.
3. Include: the change, its test, and an update to `docs/macOS-port-status.md` and to
   the interface reference if the public interface changed.
4. In the pull request, give the commands you ran, the machine, and the output. Say what
   you could not verify.
5. A reviewer who did not write the change reviews it, and it is run on a physical Mac,
   as built and signed for the hardened runtime, before it is merged.

## Public interface stability

`fexmac.h` carries a version. Additions raise the minor version. Anything that changes the
meaning or layout of an existing function or structure raises the major version and needs
an issue and agreement first. Structures carry their size so that older callers keep
working.

## Reporting a problem

See "Reporting problems" in `docs/macOS-using-the-runtime.md`. A good report becomes a
test: the smallest guest code that shows the fault, the expected x86 behaviour and what
happened instead.
