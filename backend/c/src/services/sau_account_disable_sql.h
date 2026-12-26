#ifndef VR_SAU_ACCOUNT_DISABLE_SQL_H
#define VR_SAU_ACCOUNT_DISABLE_SQL_H
/* Exact shared Rust disable_account/account_busy statements. This schema
 * owns the original accounts, operation_inbox, publish_jobs relations.
 * Neither controller selects credential bytes. */
#define VR_SAU_DISABLE_LOCK_SQL "SELECT platform::text AS platform,check_state FROM public.accounts WHERE id=$1::uuid FOR UPDATE"
#define VR_SAU_DISABLE_NAME_SQL "SELECT platform::text AS platform,name FROM public.accounts WHERE id=$1::uuid"
#define VR_SAU_DISABLE_LOGIN_SQL "SELECT EXISTS(SELECT 1 FROM public.operation_inbox WHERE runtime_engine='rust-sau-login' " \
    "AND status IN ('pending','processing') AND request_json->>'platform'=$1 AND request_json->>'account_name'=$2)"
#define VR_SAU_DISABLE_PUBLISH_SQL "SELECT EXISTS(SELECT 1 FROM public.publish_jobs WHERE account_id=$1::uuid AND state::text='submitting')"
#define VR_SAU_DISABLE_UPDATE_SQL "UPDATE public.accounts SET is_active=false,secrets_encrypted='',check_state='unchecked'," \
    "last_check_message=NULL WHERE id=$1::uuid"
#endif
