#ifndef VR_REALTIME_CONTRACT_H
#define VR_REALTIME_CONTRACT_H
#include <stdbool.h>
#include <stddef.h>
#define VR_REALTIME_MESSAGE_LIMIT 8192U
#define VR_REALTIME_TOPIC_LIMIT 32U
#define VR_REALTIME_TOPIC_BYTES 50U
typedef struct {size_t count;char values[VR_REALTIME_TOPIC_LIMIT][VR_REALTIME_TOPIC_BYTES+1U];} vr_realtime_topics;
typedef struct {vr_realtime_topics subscribed,dirty;} vr_realtime_state;
/* Offline protocol state only; no auth, DB, WebSocket, socket or timers.
 * Caller must validate UTF-8 frame, maintain connection lifetime, inject
 * original event timestamps/IDs and produce actual snapshots separately. */
bool vr_realtime_origin_allowed(const char *,size_t,const char *,size_t);
bool vr_realtime_ready(const char *connection_id,char **out);
bool vr_realtime_heartbeat(char **out);
bool vr_realtime_client(vr_realtime_state *,const char *,size_t,char **out,unsigned *close_code,bool *clear_login);
void vr_realtime_gap(vr_realtime_state *);
bool vr_realtime_notification(vr_realtime_state *,const char *,size_t,const char *event_id,const char *occurred_at,char **out);
bool vr_realtime_flush(vr_realtime_state *,char **out);
/* Resource/queue/login fixtures inject only synthetic JSON. */
bool vr_realtime_snapshot(const char *topic,const char *data,size_t data_len,const char *event_id,const char *occurred_at,char **out);
bool vr_realtime_has_topic(const vr_realtime_topics *,const char *);
/* Offline, one owned cache per connection, zero-initialized and cleared
 * on clear_login from vr_realtime_client and on connection destruction.
 * Input: already projected JSON DTO array, one row per known platform.
 * Callback borrows a changed DTO only for the call; true acknowledges
 * sending. Invalid/budget inputs emit nothing; failed callback stops the
 * poll without caching its row or later rows. Missing rows retain cache. */
typedef struct {char *last[3];} vr_realtime_login_cache;
typedef bool (*vr_realtime_login_emit)(void *,const char *,size_t);
void vr_realtime_login_clear(vr_realtime_login_cache *);
bool vr_realtime_login_poll(vr_realtime_login_cache *,const vr_realtime_state *,
                            const char *,size_t,vr_realtime_login_emit,void *);
#endif
