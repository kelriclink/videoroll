# B142 owned ZIP extraction controller (source only)

Base B107 155053b2 upload admission/spool controller; B131 ab631b4d
download and B113 f8216b7d delete require one future verified model
root/name exclusive lock. Existing whisper_zip_fixture remains fixed
synthetic 8/32MiB/1024 member fixture; its libzip C-string raw-name view
cannot prove raw NUL/encoding. No reuse as production decoder.

Rust subtitle_model_upload_v1 and subtitle_model_zip_v1: multipart wire
<=20GiB and sealed spool; typed ZIP64 central/local metadata (100k max)
first pass: backslash normalization, directory trailing '/' trimming,
reject leading slash/empty/dot/dotdot/NUL, symlinks, declared non-directory
total <=40GiB. Only then private stage, same ordered second pass; exact
sealed member metadata rechecked via lengths/SHA and scalar tuple.
Duplicate regular normalized member overwrites inside owned fresh stage,
not existing model, same as Rust. Directory/file conflict is actual
operator failure. Decoded UTF8 raw proof, encrypted/special types,
unsupported method hold/reject; stored/deflate/bzip2/lzma only per
Rust zip=2.4.2 features. No new codec. Conservative extra path/component/
depth/memory (32MiB total names) constraints, controls and directory
data held. Do not claim full ZIP wire/Unicode/ZIP64 decoder parity.

Read bounded decompressed bytes from exact qualified member (256KiB),
check actual cumulative and declared length before write, controller
computes standard CRC32 from bytes and verifies exact EOF length/CRC,
sync/close each file. Ordered last duplicate determines logical bytes;
verify actual installed dir size against this after no-replace install.
No backup or overwrite. On confirmed install later cleanup/inspection
failure never remove installed destination. NO_EFFECT proves no
partial effect, UNCERTAIN/unknown or metadata identity lost retains
whole exact transaction and lock; no further calls. Known failure uses
bounded owned handles/stage abort; release consumes only confirmed
true, no blind retry, no fake successful receipt. Transaction ownership
transferred only after full operator gate; B107 outer spool integration
must not release this transaction again after consume or uncertainty.

Concrete callbacks absent; no target enables numeric
VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT==1. Existing B107 hard false/null
operator unchanged. Need real central/local/raw/Unicode extra/ZIP64
parser, exact compression decoder and spool identity proof, root fd
nofollow, ownership/inodes/mount, shared lock across B107/B131/B113,
safe direct/raw route/auth/MIME, fsync/rename, cleanup and cancellation
proof before any activation. Controller source only; no real files,
FS, process, network, model, build/test, API status or production change.
