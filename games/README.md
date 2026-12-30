# BoardPack Game Instances (`//games/...`)

Each subdirectory is a self-contained board game instance compiled against `//engine/...` via the `boardpack_game(...)` Bazel macro in [`//bzl:boardpack.bzl`](../bzl/boardpack.bzl).

| Folder | Target | Rules Test | Audit Test | Output HTML |
|---|---|---|---|---|
| `othello/` | `//games/othello:othello` | `//games/othello:othello_rules_test` | `//games/othello:othello_audit_test` | `marsv4_othello.html` |
| `chess/` | `//games/chess:chess` | `//games/chess:chess_rules_test` | `//games/chess:chess_audit_test` | `chess_poincare130k.html` |
| `go9/` | `//games/go9:go9` | `//games/go9:go9_rules_test` | `//games/go9:go9_audit_test` | `go9_poincare32k.html` |
| `go13/` | `//games/go13:go13` | `//games/go13:go13_rules_test` | `//games/go13:go13_audit_test` | `go13_poincare128k.html` |
| `go19/` | `//games/go19:go19` | `//games/go19:go19_rules_test` | `//games/go19:go19_audit_test` | `go19_poincare256k.html` |
| `go_common/` | `//games/go_common:go_common` | _(shared Go engine & board UI)_ | — | — |
| `hex9/` | `//games/hex9:hex9` | `//games/hex9:hex9_rules_test` | `//games/hex9:hex9_audit_test` | `hex9_poincare32k.html` |
| `hex11/` | `//games/hex11:hex11` | `//games/hex11:hex11_rules_test` | `//games/hex11:hex11_audit_test` | `hex11_poincare32k.html` |
| `hexode/` | `//games/hexode:hexode` | `//games/hexode:hexode_rules_test` | `//games/hexode:hexode_audit_test` | `hexode_128k.html` |
| `connect4/` | `//games/connect4:connect4` | `//games/connect4:connect4_rules_test` | `//games/connect4:connect4_audit_test` | `connect4_sdk_demo.html` |
| `tak/` | `//games/tak:tak` | `//games/tak:tak_rules_test` | `//games/tak:tak_audit_test` | `tak_poincare20k.html` |
| `santorini/` | `//games/santorini:santorini` | `//games/santorini:santorini_rules_test` | `//games/santorini:santorini_audit_test` | `santorini_poincare20k.html` |

Build everything: `bazel build //games:suite`
Run all tests: `bazel test //games/...`
Publish to `web/`: `bazel run //games:publish`
