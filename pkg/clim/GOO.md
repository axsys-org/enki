# Native Goo vertical slice

The workbench consumes the published semantic views from the real `shuin-chat`
mount. It does not instantiate a second record store or execute a local imitation
of the action. Shuin's presentation configuration selects the recipes;
`shuin_views/render` binds them against one captured namespace snapshot.

## Start

From the Enki checkout, with the sibling Reaver checkout:

```sh
nix develop --command python3 pkg/clim/tools/world.py \
  --world .worlds/shuin-workbench --port 8134 --mount shuin-chat
```

Use a fresh directory when adding mounts. Subsequent launches with the same
world directory and port resume its namespace and saved program. Changing host
source files does not upgrade an already-saved program.

Open `/0x11/app/shuin_reflection/note` in the namespace browser. Its declared
variant view and note form appear in **Goo views**. Click **Note draft**, edit in
**Goo field /sys/content**, and click **Save note**. The choice buttons invoke the
other actions declared by the same namespace record. F4 discards the local Goo
draft and reloads; departure is guarded while dirty or pending. Ordinary F8 save
and source-publication shortcuts cannot write a Goo draft as a `/text` document.

The existing `.worlds/shrine-desktop` world is not changed by this command.
The full mount also installs Shuin's other applications and HTTP endpoints;
this surface host does not claim support for all their controls or panes.

## Boundary

`clim-goo-world` links the mount's actual compiled nominal identities. Read-only
binding runs on a worker with a 10,000 ms budget. The normalized JSON *value* is an
in-process semantic interchange: it is not serialized or sent through HTTP.
Actions carry the displayed/expected/publication evidence, route and frozen
inputs to the installed `/lib/explorer/interaction` command hand through the
ordinary feet commit path. Runtime receipts provide exact retry semantics.
Only subscription-driven captures replace the displayed namespace projection.
Unrelated worker completions/action replies survive synchronous capture calls.

`clim-goo` retains field editors independently of namespace refresh. External
changes update passive values while preserving dirty field bytes and their old
admission evidence; a subsequent stale submission is refused. Record recreation
cannot adopt an old draft. An acknowledgement only clears the fields it submitted
and only when their bytes still match the submitted bytes.

The initial `clim-nogfx-v1` surface supports `row`, `col`, `group`, text and
formatted time/duration/number/boolean leaves, keyed text inputs, and bound
invoke actions. It uses CLIM's native text, drawing, clipping and window path.
Shuin's semantic binding profile does not imply identical Parley geometry.
Field editing uses the existing native text editor, not an inline widget yet.
Unsupported capabilities, including path pickers, columns/lines and arbitrary
pane ownership, are diagnosed rather than silently made interactive.

This is not full Goo vocabulary support, a general scene-registry host, or a
native accessibility implementation. The existing development receipt-journal
limit also still applies.

## Acceptance

```sh
nix develop --command python3 pkg/clim/tools/run.py \
  --wisp build/nogfx-release-sljit/bin/wisp --reaver ../reaver-two/src \
  --gpu --timeout 600 goo-session

nix develop --command python3 pkg/clim/tools/world.py \
  --world .worlds/goo-acceptance --port 8134 --goo-check --timeout 2400
```

`--goo-check` mounts the production Shuin applications and uses the actual
reflection note and published recipes. It exercises pointer hit testing, a
Unicode native text commit, the bound save action, exact retry, a separate HTTP
client's action, subscription projection, dirty-draft retention, stale refusal,
another choice action, GPU rendering, and native window presentation. Completion
requires `src/world-check.done`; errors in the acceptance actor produce
`src/goo-check.failed`. The mount's own expected negative bootstrap tests may
print error traces and do not constitute acceptance failure.

The run leaves `world.log` and a 1400×1000 RGBA render at
`src/goo-workbench.rgba` inside its disposable world directory.
