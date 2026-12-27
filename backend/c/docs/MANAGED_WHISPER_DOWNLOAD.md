# Private managed immutable Whisper download (source only)

Continuation of the separate managed delete owner on main 3ed86a8a. The
Rust original `subtitle_model_download_v1::{snapshot,snapshot_into,
model_repository,segments,make_url,hf_base,enabled}` accepts a typed JSON
request, checks the V1 gate, resolves the repo/name/revision, handles
existence and force replacement, obtains `subtitle.asr` proxy settings,
loads the manifest, streams siblings, syncs and promotes a staged model,
then returns actual `name`, `path` and `size_bytes`. SettingsASRPage POSTs
that browser path. The original also accepts mutable revisions, configured
proxies, optional token and an isolated test registry; those are not
claimed by the bounded C path.

Restored the 4befc3e6 concrete prior managed-domain snapshot operator and
staging wave; private `POST /api/v1/subtitle/models/download` literal raw H1
receiver adapts the source of 03865ae3 without recommendation/SAU/queue
code. Internal token precedence/auth, exact content length and complete
JSON frame, peer monitor and one attempt are required. A qualified request
selects a nonembedding, anonymous, official HF exact lower-case 40-hex
commit plan. The actual root-parent supervisor offer, dedicated nonroot
identity, managed EX lock, durable journal, configured write gate and
immutable root proof from the delete source are still mandatory. No
caller-supplied root, direct URLs or arbitrary transport/credential proof.

The private setting read now uses its own startup-owned single libpq
connection rather than the older synchronous shared-pool projection. Every
generation query has an absolute maximum 5s sub-budget with exact read-only
BEGIN/SET/SELECT/COMMIT acknowledgements, an idle status check, bounded
64-byte lowercase digest of the qualified ASR Value/version/generation,
and fixed catalog/schema SQL. It neither reads a raw proxy secret nor binds
provider credentials. Presence of a proxy, unsupported settings, generation
or owner drift holds. Failed/uncertain transport discards the connection;
no reconnect or read retry. Startup connection acquisition is deliberately
outside the request budget. No actual DB connection ran in this wave.

The previous concrete immutable transport enforces qualified public-address
pinning, permitted HF/CDN redirect scope, no arbitrary network origin or
proxy/token override, manifest exact SHA commit, 4096-entry bounded ledger,
512 GiB aggregate bytes, per-entry declared size and raw LFS SHA-256 when
present. Non-LFS entries with no digest remain pinned transport receipts,
not cryptographic raw-blob identity. Recheck settings/root at publication
boundaries. Staging, backup, promotion, qualified restore and terminal
release use the actual EX journal owner; known promoted/held/uncertain
outcomes are never represented as retryable success or automatic rollback.
The actual one-operation deadline is 15 minutes; the original Rust may
spend 600s per file, so large/slow repos remain held. Filesystem authority
is a separately provisioned domain, not an existing deployed model tree.

`VR_WITH_PRIVATE_WHISPER_DOWNLOAD_H1` defaults OFF and requires the prior
`VR_WITH_PRIVATE_WHISPER_DELETE_H1` build graph and exact reviewed llhttp
package version. This adds noninstalled EXCLUDE_FROM_ALL archives and a
raw H1 frame fixture only; target-local HF-only flags do not affect normal
`vr_services` or the existing direct proxy option. Generic catalog,
diagnostic POST, arbitrary HF URL, embedding plan and related operations
remain held in this private compilation. The fixture runs exact raw parser
and immutable typed plan admission only over a local socketpair; no model
or provider authority is constructed. Positive runtime qualification still
requires the trusted private supervisor/namespace and an independently
approved private settings DB/network fixture. No compile, configuration,
execution, actual file change, DB call or network download has taken place.
Normal browser/standalone routes retain current preflight; both migration
inventory and full contract verification remain unchanged.
