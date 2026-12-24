#ifndef VR_YOUTUBE_ASSET_TIME_H
#define VR_YOUTUBE_ASSET_TIME_H

/* Original SQLx binary timestamptz -> Chrono Utc decode. PostgreSQL's
 * finite lower bound is within Chrono; the upper UTC year is 262142.
 * Only ordinary four-digit UTC dates have qualified DTO serialization
 * here. Non-serialized V1Task timestamps need only decode, not format. */
#define VR_YT_UTC_YEAR(expr) "extract(year FROM (" expr ") AT TIME ZONE 'UTC')"
#define VR_YT_UTC_INVALID(expr) \
    "(" expr " IS NULL OR NOT isfinite(" expr ") OR " VR_YT_UTC_YEAR(expr) ">262142)"
#define VR_YT_ASSET_TIME_GUARD(expr) \
    "CASE WHEN " VR_YT_UTC_INVALID(expr) " THEN 'invalid'" \
    " WHEN " VR_YT_UTC_YEAR(expr) " NOT BETWEEN 1 AND 9999 THEN 'bounded' ELSE 'ok' END"
#define VR_YT_UTC_MICROS(expr) "to_char((" expr ") AT TIME ZONE 'UTC','US')"
#define VR_YT_UTC_TIMESTAMP(expr) \
    "(to_char((" expr ") AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS') ||" \
    " CASE WHEN " VR_YT_UTC_MICROS(expr) "='000000' THEN ''" \
    " WHEN right(" VR_YT_UTC_MICROS(expr) ",3)='000' THEN '.'||left(" \
    VR_YT_UTC_MICROS(expr) ",3) ELSE '.'||" VR_YT_UTC_MICROS(expr) " END ||'Z')"

#endif
