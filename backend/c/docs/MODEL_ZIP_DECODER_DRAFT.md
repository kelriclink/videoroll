# B152 sealed libzip decoder and raw-name proof (source only)

Base B142 7f763f83 typed extraction+CRC+stage controller; future B107
sealed spool and B144 eb724228 root writer/active-use lock prerequisites.
No actual decoder call or FS operation. Numeric absent macros
VR_WITH_UNQUALIFIED_ZIP_DECODER==1 and VR_WITH_UNQUALIFIED_ZIP_OWNED_EXTRACT==1
plus trusted owner/lock/write gate **before** descriptor operations.
libzip headers not installed in system include at inspection; no
installation or build. Future pinned libzip dependency/link qualification.

Rust subtitle_model_zip_v1 uses zip 2.4.2 ZIP64/deflate/BZip2/LZMA,
typed path and CRC. C libzip raw name API is C-string only; cannot prove
raw bytes by strlen. Independent length-aware raw ZIP record proof on
exact sealed read-only regular spool fd (same mount/dev/ino, size,
mtime/ctime, owner, nlink, 0600, exact still_owned callback). All writers/
writable descriptions closed must be proven by actual operator; no
claim against hostile same UID. pread only, no reopening path. Verify
identity before and after bounded reads and libzip operations.

Single unique end-of-central-directory candidate reaching EOF;
ordinary or fixed ZIP64 EOF record/locator, legacy sentinel consistency,
single disk, exact central bounds (64MiB, 100k max), ZIP64 extra fields
in sentinel order; local/central flags/method/raw name/size/CRC agreement.
Sort local record intervals for exact contiguous no overlap/gap/prefix,
data descriptors signed or unsigned with exact width and measured gap,
verify CRC/sizes against central fields; repeat exact directory and
local extent/descriptor bounds before metadata use. DOS/Unix OS only,
Unix symlink/special file modes rejected in raw proof. No raw embedded NUL, only ASCII
or explicitly flagged valid UTF8 with raw/strict libzip names exactly
matching supplied lengths and bytes; no Unicode override extra, AES/
unclassified extra, alternative metadata encodings, multivolume, SFX,
central extensions. Known conservative holds: directory data, extra
variants, CP437/nonflagged non-ASCII, more complex ZIP64 forms.
Bound record proof independent of decompressor; no custom decompression.

libzip zip_fdopen duplicate with ZIP_CHECKCONS read-only, validate exact
entry count/index/comp/uncompressed/CRC/method/encryption/OS attrs and
raw/strict name against independent record. Revalidate raw record and
name hash on second metadata lookup; B142 still compares its own
fingerprint, path/symlink checks, cumulative size limits, ordered
duplicate behavior and CRC from actual emitted bytes. Actual
zip_fopen_index/zip_fread/zip_fclose APIs, bounded 256KiB per read,
exact EOF length. zip_fclose consumes even error; zip_discard read-only
archive, close once; changed proof/uncertainty retains transaction and
owner lock, no retry. Original fd borrowed; duplicate shares offset but
all raw reads use pread, future owner must serialize libzip and avoid
shared cursor dependence. Monotonic checks between calls, not hard
interrupt of blocking decoder/FS syscall. Actual B142/B144 wiring,
raw ingress/auth/ownership, libzip ZIP64/descriptor/codec/CRC fixtures
and production qualification held. No actual archive/FS/network/model/
process/test/build/status.

Primary technical references (source semantics, no copied text):
- https://libzip.org/documentation/zip_fdopen/
- https://libzip.org/documentation/zip_get_name/
- https://libzip.org/documentation/zip_stat/
- https://libzip.org/documentation/zip_file_get_external_attributes/
- https://libzip.org/documentation/zip_fclose/
- https://libzip.org/documentation/zip_discard/
- PKWARE APPNOTE ZIP structures: https://pkware.cachefly.net/webdocs/casestudies/APPNOTE.TXT
