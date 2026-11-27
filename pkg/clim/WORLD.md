# Native workbench in a persistent Shrine world

From Enki, with the sibling Reaver checkout containing the matching helm protocol:

```sh
nix develop --command python3 pkg/clim/tools/world.py
```

This creates `.worlds/workbench`, starts the production Eden namespace and MCP
mount at `http://127.0.0.1:8130/mcp`, and opens the native workbench as a registered
foot. Run the same command to resume the saved world. Use `--world DIRECTORY`
and `--port PORT` for another world. Stop the launcher with Ctrl-C; accepted
commits are already saved. Closing the window unsubscribes it while the world
continues serving MCP.

The namespace browser reads the live world. Its initial definition view resolves
`/sys/lib/stdlib/runtime/namespace_console` from published compiler artifacts,
including executable bindings, original source and direct PIN dependencies.
Selecting another published namespace path changes that view. Discovery is
bounded to 32 definitions and 192 paged reads. F7 opens a selected published
definition's source read-only. Select `/0x11/app/workbench/document` in the
browser to return to the editable document; F8 commits it through the foot's
revision-checked gateway. F5 evaluates through the world's compiler services;
for example, `(pails/n (add 20 22))` evaluates to `42`.

Interface extension editing, preview and activation remain session operations.
Shift-F8 exports the active overlay to `/0x11/app/overlays/<name>` with an actual
namespace commit, as well as a source file under the world's `src/overlays/`.
On restart the workbench loads saved namespace overlays through the normal
compile/preview/activate path (the first namespace page, up to 40 overlays).
Published system definitions are inspected, not overwritten by document Save.

A coalesced helm subscription invalidates the browser on external commits,
including MCP writes. The workbench captures the new snapshot and rearms after
that revision. Unrelated edits preserve the published definition model and any
uncommitted editor text; a stale document save is rejected. Reading, selecting,
presenting, and refreshing do not create namespace history events. A changed
definition model cancels outstanding argument acquisition.

The saved world contains its program as well as its namespace. Resuming it uses
that saved program; changing checkout source does not silently replace a running
world's UI. Use a fresh world directory to test a new UI build.

## Acceptance checks

```sh
nix develop --command python3 pkg/clim/tools/world.py \
  --world .worlds/live-acceptance --port 8131 --check
# Repeat the same command to test durable restart and namespace overlay loading.
```

The first run checks real published definitions/source, accepted and stale
commits, authority denial, stored overlay source, independent MCP reads/writes,
subscription refresh preserving an editor draft, three-commit coalescing,
unsubscribe, published source navigation/save protection, native rendering,
and native resource cleanup. The second run checks restored document/overlay
state and reactivation in the native workbench. Evidence includes `world.log`
and `mcp-history.json` in the test world directory.
