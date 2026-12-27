# VideoRoll C migration consolidation, 2026-12-27

The prior main was `cfe9abda90388b3b2e49d0020c18fe209279edee`; the
reviewed independent source branch was `f460888eecbf5d35dff6eca6328087d8f6c79939`.
They diverged from `3ed86a8a`. Integration merge `5cdb5ee1` resolves seven
conflicting files with both sides preserved: main's actual workdir and
terminal cleanup dispatch supersedes the older zero-candidate-only HTTP
route; the separately archived no-op source remains available. Keep the
main cleanup recovery/lease tests, the resumed HEAD and queue gateway
behavior, database connection quarantine, bounded system overview and
render controls, and additional transport/HTTP source. The independently
reviewed embedding deletion and private PostgreSQL Unix peer isolation
corrections were carried forward in `4c13d29e` and `69dee54e`.

Frozen 217-entry source inventory on the joined tree: 170 implemented,
43 partial, 4 not started. Every row remains `inventory_only` rather than
full Rust/C contract acceptance. The Rust subtree and production deployment
configuration are unchanged. Private raw roles remain default OFF.

## Merge validation

At source HEAD `69dee54ee2f49bb4bff3fb25f3ed3855f48dbae6`:

- Static JSON/C route registration agreement, Python source parsing,
  CMake conditional balance, and `git diff --check`; no merge markers.
- Fresh CMake Debug backend build (`VR_WITH_BACKEND_LIBRARIES=ON`, optional
  features default OFF), `videoroll-c` target exit 0; SHA-256
  `b1e349ef91d41ed963c0c9eca06fbc21f7279d4c5948217fe2a47df572d91f97`.
- Separate isolated build with the existing development flags
  `VR_WITH_ASR_PROVIDER_TESTS`, `VR_WITH_EMBEDDING_PROVIDER_TESTS`,
  `VR_WITH_KNOWLEDGE_WRITES`, `VR_WITH_MAINTENANCE_CLEANUP_FIXTURE_TEST`,
  `VR_WITH_SAU_CHECK_PROXY`, `VR_WITH_TRANSLATE_PROVIDER_TESTS` ON;
  `videoroll-c` target exit 0; SHA-256
  `e6b5bdfe8f09c4f5c35c4efb37dd778fc86d0fa9c14b40f224bb74cc25e45e66`.
- Compiler warnings remain; build success does not attest behavioral parity.
  No runtime tests, data mutation, deployment, or new provider calls were
  made during consolidation. Noninstalled private llhttp targets remain
  unqualified and were not built (exact libllhttp package not available).

## Retained work in the same Git repository

The original worktrees and indexes are untouched. Ten uncommitted C-source
workspaces were saved as local WIP branch snapshots. They are explicitly
not merged into usable runtime code; review them against the consolidated
main first. A dependency/build-output-only worktree is left alone.

For all other unmerged worktree commit heads, 196 distinct commits are
retained in local `refs/archive/worktrees/20261227/<sha>` refs (198
worktrees). They are not an instruction to merge every older experiment.
Use `git for-each-ref refs/archive/worktrees/20261227` to inspect them.
No worktree was deleted during consolidation.

WIP source snapshots (local branch names under `archive/20261227/`):
- `wip-terminal-youdub`: `1d7258ed1758391e4103a0d9bd450c7015519835` (5 files, base `cfe9abda`).
- `wip-sau-publish`: `3a3453a73f8daee8b5bac45cd7001c801568c94b` (7 files, base `4a30fb99`).
- `wip-model-upload`: `889666fcd645fbdeaca95c241b95fae158f9018b` (7 files, base `d52c5500`).
- `wip-raw-h1-prototype`: `a7a667e70cff3f9e84e7ee2df7e1e401053e9232` (6 files, base `5a147cd6`).
- `wip-embedding-download`: `582763c4e0a29da455c62b93a8c2331a5d1052e6` (2 files, base `227370af`).
- `wip-canonical-gate`: `532ec2913ba3c78abb31d0c1689620571f1d798f` (9 files, base `b5c1d5e4`).
- `wip-download-progress`: `c9ab17d93bd40b79b3082037c221551436432220` (1 files, base `404ff3de`).
- `wip-dictionary-rework`: `8bcbed84cf458d984d6a1b215e5ac333f7749b7d` (1 files, base `83044e4c`).
- `wip-dictionary-gated-stream`: `362e350288ac59c3e6c001d5a58e4d0a70ed1caa` (5 files, base `b5c1d5e4`).
- `wip-raw-subtitle-uds`: `2cfbd0855a981956e815c1205593965439ce3af4` (2 files, base `c97879d3`).
