#ifndef VR_ASSET_UPLOAD_LEDGER_PRIVATE_H
#define VR_ASSET_UPLOAD_LEDGER_PRIVATE_H
/* Exact existing task upload ledger SQL shared by raw native AssetInfo upload. */
static const char object_sql[] =
    "INSERT INTO storage_objects(storage_key,checksum_sha256,size_bytes,state,retain_until) "
    "VALUES($1,$2,$3::bigint,'live',now()+interval '2 days')";
static const char ref_sql[] =
    "INSERT INTO storage_object_refs(storage_key,owner_type,owner_id,role) "
    "VALUES($1,'task',$2::uuid,$3)";
static const char asset_sql[] =
    "INSERT INTO assets(id,task_id,kind,storage_key,sha256,size_bytes) "
    "VALUES($1::uuid,$2::uuid,$3::asset_kind,$4,$5,$6::bigint)";
#endif
