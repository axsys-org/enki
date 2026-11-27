# Replacement M9: implementation status

**Incomplete; do not treat the current workbench as the capstone.** Scenes A–E
cannot yet be performed in the native interface. In particular, its existing
F9/F10 controls still select the old precompiled alternate. This file separates
the implemented prerequisites from the missing integrated behavior.

## Implemented

- `clim-registry.resolve-with-trace` captures the actual selected executable and
  all candidates, with kind, scope, type, view, applicability, shadowing and
  ambiguity reasons. Each publication retains its exact registry identity;
  explanations do not consult a subsequently changed registry. `views` discovers
  explicit presenter views using the same eligibility rules.
- `clim-present` catches delayed exceptions in presenter output. A repeated
  semantic identity in a different view is allowed, so a metapresenter can use a
  bounded `Base` leaf. Repeating the same identity/view still stops expansion.
- Reaver `c9f99f28` exposes its existing compiler as
  `(#module reaver-compiler)`. `compile-form(environment, context, AST)` returns
  the normal compiler expression. There is no new interpreter or VM opcode.
  The low-level API is not a sandbox.
- `clim-author` uses that compiler and the existing reader, with a closed
  environment of pure bindings. Raw compiler directives, module loading, native
  operations and PLAN constructors are unavailable. Trusted embedding additions
  must themselves be pure. Source length/nesting are limited; execution is not
  fuel bounded.
- `clim-live` separates source drafts, compiled candidate sets, preview and
  activation. Candidate descriptors contain id, kind, type, view, priority and
  implementation. Scope, revision and source provenance are assigned by the
  controller. It validates metadata and implementation shapes, rejects duplicate
  ids, checks current references when forking, checks expected revisions, and
  requires scope grants at preview and activation. Preview renders 2–16 supplied
  objects through the real publication function, retaining the active registry on
  failure. Failed previews clear prior pending candidates. Sets activate atomically
  through the existing registry; this is not a second resolver.
- `clim-reflect` supplies semantic interface-definition/explanation objects,
  baseline presenters and a typed edit-definition command planner. Tests author
  a metapresenter from source, render its own definition, edit it and inspect the
  next revision. The command's native editor effect is not wired yet.

## Observed execution

The following passed with `build/nogfx-release-sljit/bin/wisp`:

| Test | Evidence |
| --- | --- |
| `runtime-compiler` | Ordinary Reaver lambdas compile against explicit environments; edited arithmetic changes behavior. |
| `author` | Pure source compilation, closures, recursion inside an authored function, lexical bindings; unknown names, module loading, native reads, raw pins and malformed syntax rejected. |
| `explanation` | Same id/revision in two scopes resolves to the correct executable; shadowing and rejected views/scopes; distinct occurrence identities; lazy label failure contained. |
| `live` | Two-object previews; source changes `LIVE: foo` to `3` in one process; atomic multi-definition installation; stale revisions/references and denied grants rejected; compile/preview errors preserve active definitions; revert/recover. |
| `live-reflection` | Authored metapresenter renders its own definition and a base-view leaf; editing yields `EDITED compact-definition revision 2`; explanation selects revision 2; activation denied after grants are removed. |
| `present`, `meta`, `commands`, `translators` | Existing regression tests pass. |

Source snippets are saved verbatim in `extensions/`. They are copied into the
test session as data, **not imported or activated at startup**. The test files
show the exact compiler, preview, activation and explanation calls. They are
backend reproductions, not a substitute for a native operator script.

Run from the repository root, using the updated adjacent Reaver checkout:

```sh
python3 pkg/clim/tools/run.py --reaver ../reaver-two/src \
  --wisp build/nogfx-release-sljit/bin/wisp --timeout 180 live
python3 pkg/clim/tools/run.py --reaver ../reaver-two/src \
  --wisp build/nogfx-release-sljit/bin/wisp --timeout 180 live-reflection
```

An old `--session` snapshot does not contain the reflected compiler. Start a
fresh session once after updating Reaver; runtime edits within it do not restart
the process.

## Containment blocker

`Try` catches exceptions but does not impose an execution budget. Actor fuel
currently provides scheduling fairness, not a caller-selected evaluation limit.
`CloseHandle` revokes a mailbox capability; it does not cancel a running actor.
Evaluating an authored recursive closure at top level stalled a test until its
external process timeout (10/45 seconds); wrapping the recursion in a function
and calling it with a finite input passed. Source size and record-depth limits
do not address this failure mode.

The stalled expression was
`(letrec ((f (lambda (x) (Ifz x 1 (Mul x (f (Dec x))))))) f)`.
This is an observed compiler/evaluation limitation even for a function intended
to terminate on finite inputs, not just a hypothetical deliberately infinite loop.

The new synchronous authoring/preview APIs therefore are **not connected to the
UI event handler**. Doing that now would let an edited definition prevent F12
recovery from running. The missing general facility is a cancellable or fuel-
bounded evaluation boundary covering compilation, preview and active presenter
evaluation. Successful sampled previews cannot prove subsequent calls terminate.
This is a prerequisite for safely enabling arbitrary authored implementations in
the live workbench, not a claim that the rest of M9 is finished.

## Gates still unfulfilled

| Gate | Remaining work |
| --- | --- |
| G1 | Wire universal Explain and source navigation into the native interface; include actual domain dependency tokens and sheet context. Backend provenance passes. |
| G2 | Connect edited source, isolated preview and activation to ordinary editor/listener interactions through the bounded evaluation boundary. Backend compilation passes. |
| G3 | Generic second semantic pane, graph layout and cross-pane acquisition; current backend identity checks are insufficient. |
| G4 | Real eight-definition fixture with introspected references, source-authored path command, unseen generated-graph tests and result-command composition. |
| G5 | Live authored translator flow, eligible highlighting, prompt evidence and explicit acquisition cancellation/pinning on activation. Existing translator tests alone do not pass this gate. |
| G6 | Perform the tested semantic metapresenter edits through its rendered native output and the ordinary editor. No native metacircular flow is claimed. |
| G7 | Bounded/cancellable live evaluation, structured fault presentation and independent recovery under runtime and metapresenter failures. Exception-only backend checks are partial. |
| G8 | Dependency-directed invalidation for new registrations, invocation counters and full-recompute comparison. |
| G9 | Named-overlay history/rollback, disable/re-enable, authorized durable namespace storage and second-session reload. Source sample files are not evidence of durable overlays. |
| G10 | A second domain extended through the completed ordinary interface without framework changes. |

No native operator script, complete saved dependency-analysis extension, or
before/after native screenshots are supplied because that flow is not yet built.
