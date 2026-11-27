# M9 operator walkthrough

Start a clean workbench (no dependency extension is installed):

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu --interactive --overlay-store /tmp/enki-m9-overlays workbench-app
```

The left browser includes the actual A–H executable definitions below the
namespace roots. Use the window's zoom control if needed to fit the screen.
Tab changes pane focus; wheel scrolling moves the focused semantic/editor pane.

## A. Follow an occurrence to its implementation

1. Click **Definition A** in the browser. The inspector says `Definition A`.
2. Press **F4**. The upper-right pane shows its explanation, including the
   selected `definition-text` presenter and rejected candidates.
3. Click **Presenter definition-text @ 1** in that explanation, then **F7**.
   The existing editor opens the actual source. The status names the local
   overlay and base revision. This uses the registered Edit definition command.
4. To inspect any trace field structurally, click it and press **F3** to cycle
   the ordinary inspector to **Raw**. Raw bypasses authored presenters.

## B. Author the dependency view

The exact first source input is the complete contents of
[`extensions/dependencies.rvr`](extensions/dependencies.rvr), wrapped as:

```lisp
(overlay "dependency-lab"
  ;; Paste the descriptor list from dependencies.rvr here.
)
```

The normalized replay constructs precisely that text; no compiled variant is
selected. It includes the graph presenter, typed breadth-first path command and
result presenter as one atomic candidate set. They may also be authored as
separate descriptor lists if desired.

1. Select all text in the source editor and paste that expression.
2. Press **F9**. The secondary pane displays an actual candidate rendering.
   The status names `dependency-lab`, the base revision and the activation key.
   At least two distinct matching objects are used; the active registry has
   not changed.
3. Press **F10**. Click **Definition A** in the browser. Press **F3** twice
   (`Summary → Raw → dependencies`). The graph contains ordinary presented
   definitions and reference edges, including H's self-loop.
4. Press **Ctrl-F6** to open the same semantic value as an independent textual
   presentation. To keep D as the second endpoint, click browser **Definition D**,
   press Ctrl-F6, then click browser **Definition A** again.

## C. Compose typed interactions

1. Press **F1**, use Up/Down to choose **Find dependency path**, then Enter.
2. Click A's node in the graph, then `Definition D` in the textual second pane.
   Eligible records are highlighted and acquired values appear in the bottom
   prompt. Press Enter. The result is `A → B → D` (the deterministic shortest
   path); its nodes are ordinary Definition presentations.
3. Open F1, choose **Inspect definition**, select D in the result, press Enter.
4. Return to browser A and the dependencies view. Start Find dependency path
   again and click the `-> B` edge. It is ineligible before a translator exists.
5. Click the source editor; replace its text with the exact contents of
   [`extensions/reference-target.rvr`](extensions/reference-target.rvr).
   F9 previews, F10 activates. Any active acquisition is explicitly cancelled.
6. Restart Find dependency path and click the edge. The prompt identifies
   **Definition B**. Equal-ranked translators, if added, open a choice menu;
   Up/Down and Enter select explicitly. Escape cancels acquisition.

## D. Extend the explanation interface itself

1. Click the dependency graph's heading, then F4. Follow its graph presenter
   definition to its source just as in Scene A. Translator definitions also
   appear as semantic candidates in the generic trace.
2. Replace the editor contents with
   [`extensions/metapresenter.rvr`](extensions/metapresenter.rvr), then F9/F10.
3. Click the dependency graph heading and press F4 again. The explanation is
   now the newly authored **Provenance** graph, with scope, selected and
   shadowed definition nodes.
4. Click that graph's **Provenance** heading and press F4. Its explanation now
   includes **Presenter compact-provenance** as a normal definition node.
5. Click that definition node and press F7. The editor opens the source that
   just rendered the explanation. Change the literal `Provenance` to
   `Edited provenance` in that buffer. F9/F10.
6. Explain the explanation again. Its title changes and its selected presenter
   identifies the newly activated revision. The automated replay checks revision
   4 after the three initial activations and this edit. No restart occurs.

## E. Failure, rollback and export

- Enter incomplete source such as `(lambda` and press F9. Inspectable diagnostics
  appear in the secondary pane; the working main publication/registry remains.
- To exercise an unpreviewed runtime failure, edit a presenter to throw only for
  C, preview while A is selected (samples A and B), activate, then select C.
  The failing occurrence becomes a local fault record with source provenance.
  The automated tests additionally cover a metapresenter that throws only for
  a later `dependencies` explanation and an infinitely recursive presenter.
- **F11** restores the preceding registry version. **Shift-F11** disables the
  overlay; press it again to re-enable its stored definitions.
- **F12** enters independent safe mode. It does not resolve an authored command
  or presenter. F11 restores a prior version; Shift-F11 restores stored definitions.
- **Shift-F8** saves the current stored overlay source through the authorized
  namespace commit path and exports `overlays/dependency-lab.rvr`. Do not use
  plain F8 for this: plain F8 saves the ordinary domain document.
- Close the window. The runner prints the exported file under the requested
  `--overlay-store` directory.

Open a second workbench with a different, newly generated executable module:

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --timeout 600 --gpu --interactive --generated-definitions 13 \
  --overlay /tmp/enki-m9-overlays/dependency-lab.rvr workbench-app
```

The same graph view, command and translator work on the new module. A session
without `--overlay` remains baseline-only. For a second domain, paste
[`extensions/registry-history.rvr`](extensions/registry-history.rvr), F9/F10,
then choose **Inspect registry history** from F1. It defines fresh types and
renders actual registry versions captured at compilation, using the same tools.

## Automated replay

`tests/capstone-native.rvr` specifies normalized text, pointer, scroll and key
events for these actions and asserts their semantic results. `capstone-durable`
uses the actual source exported by that run, performs the real namespace commit,
and tests denied/stale writes. `capstone-reload` verifies the saved artifact in a
new process with and without the overlay. See `M9_STATUS.md` for commands and
coverage boundaries.
