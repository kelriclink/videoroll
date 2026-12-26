# Private embedding deletion source lane (default OFF)

Rust oracle: `rust/src/subtitle_embedding_v1.rs::delete_model,config,directory`,
`subtitle_translate_settings_v1::view`, and `subtitle_models_v1::name_is_valid`.
The write gate precedes model-name validation (unlike Whisper). The model
directory is selected from effective `subtitle.translate.rag_embedding_model_dir`;
delete does not consult provider, model repository/revision, local device, or
embedding dimensions (those affect download/inference, not this operation).
Rust checks direct real directory and canonical parent; missing child is
idempotent 200 with `{"deleted":true}`. Static list/download are not deletable.

This private source role reuses the actual durable removal journal and raw
literal H1 parser, not the Whisper environment path. The role accepts only an
explicit nonblank stored string which Rust trims to the exact disposable
`/tmp/vr-embedding-delete-fixture-XXXXXX/models` root. Its dedicated Unix PG
connection is selected by the fixed URI
`postgresql:///vr_embedding_delete_fixture?host=/tmp/vr-embedding-delete-fixture-XXXXXX/pg&port=5432`.
No TCP/default/ordinary production DSN or raw credentials are accepted.
The fixture-specific connection rejects all PG environment overrides and uses
exact structured libpq host/database/port arguments; it pins the actual Unix
socket file before startup and verifies AF_UNIX getpeername, peer UID/PID and
client/socket identity before and after each config transaction. No reconnect.
The actual dedicated read-only transaction projects only root+generation
digest; the same config generation and exact root must be selected again for
the request before the supervised journal operation. Rust selects config once
per operation; thereafter the trusted root supervisor exclusively owns
all writers and model users for the exact descriptor-pinned EMBEDDING domain.
The existing root, protected lock, parent credential, private namespace and
orphan checks still apply. The journal records intent, verified quarantine,
rename, durable deletion and acknowledged release; uncertainty retains evidence.
Missing child returns 200 only with actual ENOENT under the exact verified EX
owner and acknowledged release, not a synthetic absence receipt.

`VR_WITH_PRIVATE_EMBEDDING_DELETE_H1` defaults OFF and requires the separately
reviewed llhttp managed-owner build option. The distinct internal EXCLUDE_FROM_ALL
archives are not installed or linked into ordinary LWS/vr_services, nor should
they be co-linked with the Whisper archives. No runtime fixture driver or
activation exists; a future qualification must provision and attest the PG
socket/instance, exact root, namespace and trusted supervisor, and test positive
actual Rust/C deletion and uncertainty/cleanup in isolation. The added
parser-only frame fixture is source-only and must not be mistaken for a
filesystem or database test. No external HF download, embedding execution,
default-root or dynamic production configuration activation, encoded/nonliteral
URI, active model-user bypass, arbitrary filesystem root, or automatic orphan
cleanup is authorized. API inventory remains partial pending qualification.
