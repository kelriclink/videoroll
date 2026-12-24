# Dormant model-delete filesystem admission (read-only fixture)

This follows the existing active gate/name-only rejection preflight, not
a route activation. Source comparison:

- `rust/src/subtitle_models_v1::{remove_model,model_dir,name_is_valid}`:
  Unicode trim/name then write gate; canonicalizes root before stat of
  candidate. Missing/dangling root is I/O 500; missing candidate in
  valid root is 404. File or symlink (including dangling and loop
  symlinks) is invalid 400. Only then would original remove_dir_all.
- `rust/src/subtitle_embedding_v1::{delete_model,writes_enabled,config,directory}`:
  gate then name, effective original configured model directory. Candidate
  symlink_metadata precedes canonicalization: missing candidate including
  missing/dangling root is a genuine successful no-op deleted:true.
  Regular file or symlink is invalid; root regular file causes ENOTDIR/I/O
  500. Real candidate must canonicalize to a direct child of canonical
  root before original would remove_dir_all.
- `rust/src/error.rs` maps not-found/invalid/I/O to 404/400/500. Existing
  C `subtitle_model_delete.c` implements only active gate/name rejection,
  not filesystem or config access.

New dormant `vr_model_delete_fixture_inspect` does not delete or grant a
delete capability, read model/child contents, enumerate children, open
actual model paths, query DB, use environment config or register HTTP.
It checks only a fixed private synthetic marker under an owned 0700
directory FD; fixed fixture root variants and pre-qualified ASCII model
name. Linux openat2 anchors root resolution within fixture (BENEATH,
NO_XDEV, NO_MAGICLINKS) permits a bounded internal relative root alias;
absolute/escaping/loop root alias or unsupported kernel is held, no
unguarded fallback. Candidate fstatat is nofollow; non-directory refused;
real directory must be an O_PATH direct child using BENEATH/NO_XDEV/
NO_SYMLINKS and matching pre/pinned/post device+inode. No child reads.
A real directory yields internal WOULD_REMOVE, never deleted:true.
Absence yields status as above (embedding no-op only). This is a bounded
read-only snapshot, not a reusable destructive authorization; concurrent
external root/child rename and actual deletion ownership require fresh
validation in any future runtime. Private fixture root is exclusive to
test harness; no live caller changed.

Dedicated differential test compiles original Rust spawn_blocking
filesystem closures, replacing exactly one destructive call in each
with a function returning Held, asserting no residual remove_dir/
remove_file call. All actual Rust canonicalize/stat and error category
logic remains. Generated inert directories, file, symlinks (including
root aliases, candidate links and internal missing), absent responses,
WOULD_REMOVE marker, root/candidate invalidity, conservative absolute/
escape/loop root holds, invalid name/marker guard. Compare exact 200
no-op body and other statuses, and fingerprint inode, metadata, content
before/after. The harness creates and cleans only its private temporary
fixtures; no destructive API/service/core invoked. No actual model paths
or real user data. No registry, ingress, production changes.

Build and run (test-only):
```sh
cmake --build backend/c/.deps/cmake-debug --target vr_subtitle_model_delete_fixture_test -j1
python3 -B -u backend/c/tests/subtitle_model_delete_fixture_differential.py backend/c/.deps/cmake-debug/vr_subtitle_model_delete_fixture_test
```
