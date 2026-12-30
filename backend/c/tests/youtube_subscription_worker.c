#define _POSIX_C_SOURCE 200809L
#include "youtube_subscription_startup.h"
#include "youtube_direct_rss_transport.h"
#include "videoroll/catalog_dns.h"
#include "youtube_subscription_controller_common.h"
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* No runtime callback or provider switch is installed. Only the isolated
 * test executable supplies a synthetic synchronous flat delivery. */
bool vr_subscription_fixture_flat(const vr_youtube_subscription_intent *,
    bool (*heartbeat)(void *),void *,vr_source_provider_delivery *);
typedef struct {
    uint64_t interval;
    int64_t ttl;
    size_t completed,failed,skipped,ticks,pauses;
} vr_subscription_run;

static bool decimal(const char *text, bool sign) {
    if (!text) return false;
    if (*text == '+' || (sign && *text == '-')) ++text;
    return *text && strspn(text, "0123456789") == strlen(text);
}

static uint64_t interval_seconds(void) {
    const char *raw = getenv("YOUTUBE_SOURCE_SCAN_TICK_SECONDS");
    if (!decimal(raw, false)) return 30;
    errno = 0;
    uintmax_t value = strtoumax(raw, NULL, 10);
    if (errno || value > UINT64_MAX) return 30;
    return value < 15 ? 15 : (uint64_t)value;
}

static int64_t ttl_seconds(void) {
    const char *raw = getenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS");
    if (!decimal(raw, true)) return 900;
    errno = 0;
    intmax_t value = strtoimax(raw, NULL, 10);
    if (errno || value < INT64_MIN || value > INT64_MAX) return 900;
    return value < 60 ? 60 : (int64_t)value;
}

typedef struct {
    const vr_subscription_worker *worker;
    vr_youtube_subscription_due *claim;
    vr_error *error;
    uint64_t interval;
    int64_t last, next;
    bool held;
} scan_lease;

static bool heartbeat(void *context) {
    scan_lease *lease = context;
    if (lease->held) return false;
    lease->held = true;
    int64_t now = subscription_clock_ms();
    if (now < lease->last || !vr_subscription_worker_direct_claim_valid(
            lease->worker, lease->claim, lease->error)) return false;
    lease->last = now;
    if (now >= lease->next &&
        (!vr_subscription_worker_renew(lease->worker, lease->claim, lease->error) ||
         !subscription_heartbeat_schedule(lease->interval, &lease->last, &lease->next))) return false;
    lease->held = false;
    return true;
}

static vr_source_provider_outcome flat_event(scan_lease *lease,
        const vr_youtube_subscription_intent *intent, const atomic_bool *stop) {
    vr_source_provider_delivery delivery = {0};
    if (!vr_subscription_fixture_flat(intent, heartbeat, lease, &delivery) ||
        !subscription_delivery_shape(intent->phase, &delivery) || !heartbeat(lease))
        return VR_SOURCE_PROVIDER_HELD;
    vr_source_provider_feed feed = {0};
    const char *detail = NULL;
    vr_source_provider_outcome result = subscription_fixture_decode(&delivery, stop, &feed, &detail);
    bool applied = (result == VR_SOURCE_PROVIDER_OK || result == VR_SOURCE_PROVIDER_FAILED) &&
        heartbeat(lease) && vr_subscription_worker_flat_attempt(lease->worker, lease->claim,
            intent->phase, result == VR_SOURCE_PROVIDER_OK, feed.items, feed.count, lease->error);
    vr_source_provider_feed_clear(&feed);
    return applied ? result : VR_SOURCE_PROVIDER_HELD;
}

static vr_youtube_subscription_finish_outcome scan_claim(scan_lease *lease, const atomic_bool *stop) {
    if (!subscription_heartbeat_schedule(lease->interval, &lease->last, &lease->next))
        return VR_SUB_FINISH_HELD;
    vr_youtube_subscription_intent intent;
    if (!vr_subscription_worker_view(lease->worker, lease->claim, &intent)) return VR_SUB_FINISH_HELD;
    while (intent.phase < VR_SUB_FEED_READY) {
        if (!heartbeat(lease)) return VR_SUB_FINISH_HELD;
        vr_youtube_subscription_phase phase = intent.phase;
        vr_source_provider_outcome outcome = phase == VR_SUB_RSS
            ? vr_subscription_worker_execute_direct_rss(lease->worker, lease->claim, lease->error)
            : flat_event(lease, &intent, stop);
        if (outcome != VR_SOURCE_PROVIDER_OK && outcome != VR_SOURCE_PROVIDER_FAILED)
            return VR_SUB_FINISH_HELD;
        if (!vr_subscription_worker_view(lease->worker, lease->claim, &intent)) return VR_SUB_FINISH_HELD;
        if (subscription_event_classify(phase, intent.phase != VR_SUB_FEED_FAILED, outcome,
                                        intent.phase, lease->error) == SUB_EVENT_HELD)
            return VR_SUB_FINISH_HELD;
    }
    if (!heartbeat(lease)) return VR_SUB_FINISH_HELD;
    char *report = NULL;
    size_t length = 0;
    vr_youtube_subscription_finish_outcome result = vr_subscription_worker_finish(
        lease->worker, lease->claim, &report, &length, lease->error);
    free(report);
    return result;
}

static vr_subscription_scope_result scan_due(const vr_subscription_worker *worker,
        const atomic_bool *stop, vr_subscription_run *run, vr_error *error) {
    vr_youtube_subscription_ids ids = {0};
    vr_subscription_scope_result status = vr_subscription_worker_list_direct(worker, &ids, error);
    if (status != VR_SUB_SCOPE_READY) return status;
    for (size_t i = 0; i < ids.count; ++i) {
        scan_lease lease = {.worker = worker, .error = error,
                            .interval = subscription_heartbeat_interval(run->ttl)};
        vr_subscription_scope_result claim = vr_subscription_worker_claim_direct(
            worker, ids.ids[i], run->ttl, &lease.claim, error);
        if (claim == VR_SUB_SCOPE_SKIPPED) { ++run->skipped; continue; }
        if (claim != VR_SUB_SCOPE_READY) { status = claim; break; }
        vr_youtube_subscription_finish_outcome outcome = scan_claim(&lease, stop);
        /* Memory cleanup only: an uncertain COMMIT must never trigger release,
         * replay, a second provider, or a second scan of this snapshot. */
        vr_youtube_subscription_free(lease.claim);
        if (outcome == VR_SUB_FINISH_SUCCEEDED) ++run->completed;
        else if (outcome == VR_SUB_FINISH_FAILED) ++run->failed;
        else { status = VR_SUB_SCOPE_HELD; break; }
    }
    vr_youtube_subscription_ids_clear(&ids);
    return status;
}

static bool delay_after_scan(uint64_t seconds, const atomic_bool *stop) {
    /* Relative, never anchored to tick start. Bound stop latency to one second
     * and avoid time_t overflow even for the maximum unsigned setting. */
    while (seconds-- && !atomic_load(stop)) {
        struct timespec remaining = {.tv_sec = 1};
        int rc;
        do {
            rc = clock_nanosleep(CLOCK_MONOTONIC, 0, &remaining, &remaining);
        } while (rc == EINTR && !atomic_load(stop));
        if (rc && rc != EINTR) return false;
    }
    return true;
}

static vr_subscription_scope_result vr_subscription_fixture_run(vr_db_pool *db, const vr_config *config,
        const atomic_bool *stop, bool once, vr_subscription_run *run, vr_error *error) {
    if (!run || !config || !stop || !error) return VR_SUB_SCOPE_HELD;
    *run = (vr_subscription_run){.interval = interval_seconds(), .ttl = ttl_seconds()};
    vr_error_clear(error);
    if (!config->source_scanner_enabled) return VR_SUB_SCOPE_SKIPPED;
    if (run->ttl > 3600 || atomic_load(stop)) return VR_SUB_SCOPE_HELD;
    vr_subscription_worker *worker = vr_subscription_worker_create(db, config, stop, error);
    if (!worker) return VR_SUB_SCOPE_HELD;
    vr_subscription_scope_result status;
    do {
        status = scan_due(worker, stop, run, error);
        if (status != VR_SUB_SCOPE_READY && status != VR_SUB_SCOPE_SKIPPED &&
            status != VR_SUB_SCOPE_PAUSED) break;
        if (status == VR_SUB_SCOPE_PAUSED) ++run->pauses;
        ++run->ticks;
        vr_error_clear(error);
        if (once || atomic_load(stop)) break;
        if (!delay_after_scan(run->interval, stop)) { status = VR_SUB_SCOPE_ERROR; break; }
    } while (!atomic_load(stop));
    vr_subscription_worker_destroy(worker);
    return status;
}


#define A "279f5128-211d-4bc7-9e29-50bbe63b2c31"
#define B "279f5128-211d-4bc7-9e29-50bbe63b2c32"
#define FIRST " FROM youtube_sources WHERE id='" A "'"
#define SECOND " FROM youtube_sources WHERE id='" B "'"
#define PROXY "{\"proxy\":\"http://proxy.invalid:8080\"}"
#define PAUSE "INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{\"paused\":true}')"
static vr_db_pool *db,*observer;
static atomic_bool stop;
static vr_config config;
static vr_subscription_run run;
static unsigned flat,dns,wire,locks,commits,waits,snapshots,renews,dedupe_pages;
static int elapsed;
enum scenario { EMPTY, ORDER, LIST_PROXY, LIST_PAUSE, LIST_STOP, LIST_BUSY, PAUSE_NEXT, MODE_NEXT,
    CLAIM_STOP, SCOPE_ERROR,
    FLAT_HOLD, FLAT_PROXY, FLAT_STOP, LEASE_LOST, DNS_PROXY, SOCKET_PROXY, PARSE_PROXY,
    ITEM_PROXY, ITEM_STOP, FINISH_PROXY, FINISH_STOP, CLAIM_ACK, RENEW_ACK, ITEM_ACK, FINISH_ACK, RESIDENT,
    INTAKE_STOP, INTAKE_LOST, INTAKE_ACK, INTAKE_SLOW };
static enum scenario mode;

static vr_db_result *query(const char *sql,const char *value){
    vr_error error={0};vr_db_result *r=NULL;
    if(!vr_db_query_params(observer,sql,value?1:0,value?(const char *const[]){value}:NULL,&r,&error)){
        fprintf(stderr,"fixture statement failed: %s (%s)\n",sql,error.message);abort();
    }
    return r;
}
static void exec(const char *sql){vr_db_result_free(query(sql,NULL));}
static void truth(const char *sql){
    vr_db_result *r=query(sql,NULL);
    const char *v=vr_db_result_rows(r)==1?vr_db_result_value(r,0,0,NULL):NULL;
    if(!v||strcmp(v,"t")){fprintf(stderr,"scenario %d: %s\n",mode,sql);abort();}
    vr_db_result_free(r);
}
static void settings(const char *value){
    vr_db_result_free(query("INSERT INTO app_settings(key,value_json) VALUES ('youtube.settings',$1::jsonb) "
        "ON CONFLICT(key) DO UPDATE SET value_json=excluded.value_json",value));
}
static void reset(enum scenario s){
    flat=dns=wire=locks=commits=waits=snapshots=renews=dedupe_pages=0;elapsed=0;mode=s;
    config=(vr_config){.source_scanner_enabled=true};atomic_store(&stop,false);
    exec("DELETE FROM app_settings WHERE key IN ('workflow.global_pause','youtube.settings')");
    exec("DELETE FROM youtube_sources WHERE id IN ('" A "','" B "')");
    exec("INSERT INTO youtube_sources(id,source_type,source_id,auto_process) VALUES "
        "('" B "','channel','UC0123456789012345678901',false),('" A "','playlist','PL0123456789012345678901',false)");
}

/* A second PG connection mutates the exact setting between the snapshot
 * and the claim, or after the advisory lock but before an intake write. */
bool __real_vr_db_transaction_query(vr_db_transaction *,const char *,int,const char *const *,vr_db_result **,vr_error *);
bool __wrap_vr_db_transaction_query(vr_db_transaction *tx,const char *sql,int n,const char *const *args,
                                   vr_db_result **r,vr_error *e){
    if(strstr(sql,"LOCK TABLE app_settings")&&++locks==3&&mode==FINISH_PROXY)settings(PROXY);
    if(mode==SCOPE_ERROR&&strstr(sql,"LOCK TABLE app_settings")){
        vr_error_set(e,VR_ERROR_UNAVAILABLE,"fixture settings lock lost");return false;
    }
    bool ok=__real_vr_db_transaction_query(tx,sql,n,args,r,e);
    if(!ok)return false;
    if(strstr(sql,"SELECT id::text FROM youtube_sources WHERE enabled")){
        ++snapshots;
        if(mode==LIST_PROXY)settings(PROXY);
        if(mode==LIST_PAUSE)exec(PAUSE);
        if(mode==LIST_STOP)atomic_store(&stop,true);
        if(mode==LIST_BUSY)exec("UPDATE youtube_sources SET scan_lock_owner='other',scan_lock_until=now()+interval '1 minute' WHERE id='" A "'");
    }
    if(strstr(sql,"UPDATE youtube_sources SET scan_lock_owner=")){
        if(mode==CLAIM_STOP)atomic_store(&stop,true);
        /* SHARE must cover an absent row too, until claim COMMIT. */
        vr_db_transaction *other=NULL;vr_db_result *result=NULL;vr_error failure={0};
        assert(vr_db_transaction_begin(observer,&other,&failure));
        assert(!__real_vr_db_transaction_query(other,"LOCK TABLE app_settings IN ROW EXCLUSIVE MODE NOWAIT",
                                               0,NULL,&result,&failure));
        vr_db_result_free(result);vr_db_transaction_rollback(other);
    }
    if(strstr(sql,"UPDATE youtube_sources SET scan_lock_until="))++renews;
    if(mode>=INTAKE_STOP && strstr(sql,"SELECT source_id FROM ingested_videos WHERE platform='youtube' AND source_id IN (")){
        assert(renews==dedupe_pages && n==(dedupe_pages?1:500));
        ++dedupe_pages;
        elapsed+=21; /* cross the 20-second renewal boundary without sleeping */
        if(mode==INTAKE_STOP)atomic_store(&stop,true);
        if(mode==INTAKE_LOST)exec("UPDATE youtube_sources SET scan_lock_owner='replacement' WHERE id='" A "'");
    }
    if(mode==INTAKE_SLOW && strstr(sql,"INSERT INTO tasks")){
        assert(renews==2);
        elapsed+=21;
    }
    if(mode==ITEM_PROXY&&strstr(sql,"pg_advisory_xact_lock"))settings(PROXY);
    if(mode==ITEM_STOP&&strstr(sql,"INSERT INTO tasks"))atomic_store(&stop,true);
    if(mode==FINISH_STOP&&strstr(sql,"SET last_scan_finished_at="))atomic_store(&stop,true);
    return true;
}
bool __real_vr_db_transaction_commit(vr_db_transaction *,vr_error *);
bool __wrap_vr_db_transaction_commit(vr_db_transaction *tx,vr_error *error){
    if(!__real_vr_db_transaction_commit(tx,error))return false;
    ++commits;
    if(mode==MODE_NEXT&&commits==3)settings(PROXY);
    if((mode==CLAIM_ACK&&commits==1)||((mode==RENEW_ACK||mode==ITEM_ACK)&&commits==2)||
       (mode==INTAKE_ACK&&commits==2)||(mode==FINISH_ACK&&commits==3)){
        vr_error_set(error,VR_ERROR_UNAVAILABLE,"fixture lost acknowledgement");return false;
    }
    return true;
}

int __real_clock_gettime(clockid_t,struct timespec *);
int __wrap_clock_gettime(clockid_t id,struct timespec *time){
    int rc=__real_clock_gettime(id,time);
    if(!rc&&id==CLOCK_MONOTONIC)time->tv_sec+=elapsed;
    return rc;
}
int __wrap_clock_nanosleep(clockid_t id,int flags,const struct timespec *delay,struct timespec *remaining){
    (void)remaining;assert(mode==RESIDENT&&id==CLOCK_MONOTONIC&&!flags&&delay->tv_sec==1);
    ++waits;assert(waits<=16);
    if(waits==1){assert(run.ticks==1&&run.completed==2&&renews==5);exec(PAUSE);}
    if(waits==16){assert(run.ticks==2&&run.pauses==1);atomic_store(&stop,true);}
    return 0;
}

bool vr_subscription_fixture_flat(const vr_youtube_subscription_intent *intent,
        bool (*heartbeat)(void *),void *ctx,vr_source_provider_delivery *out){
    assert(!waits);++flat;
    if(mode==ORDER){
        assert((flat==1)==!strcmp(intent->canonical_type,"playlist"));
        assert(intent->phase==(flat==3?VR_SUB_SHORTS:VR_SUB_PRIMARY));
    }
    if(mode==FLAT_HOLD)return false;
    if(mode==FLAT_PROXY)settings(PROXY);
    if(mode==FLAT_STOP)atomic_store(&stop,true);
    if(mode==LEASE_LOST)exec("UPDATE youtube_sources SET scan_lock_owner='replacement' WHERE id='" A "'");
    if(mode==PAUSE_NEXT)exec(PAUSE);
    if(mode==RESIDENT||mode==RENEW_ACK)elapsed+=21;
    if(!heartbeat(ctx))return false;
    const char *line="";
    if(mode==ORDER&&flat==2)line="{\"id\":\"fixture0001\"}";
    if(mode==ITEM_PROXY||mode==ITEM_STOP||mode==ITEM_ACK)line="{\"id\":\"fixture0002\"}";
    *out=(vr_source_provider_delivery){.kind=VR_SOURCE_PROVIDER_FLAT,.transfer_completed=true,
        .process_exit_code=mode==ORDER&&flat==1,.body=(const unsigned char *)line,.body_length=strlen(line)};
    return true;
}
bool __wrap_vr_catalog_dns_resolve(const char *host,uint16_t port,const atomic_bool *cancel,vr_catalog_addresses *out){
    ++dns;assert(!strcmp(host,"www.youtube.com")&&port==443&&cancel==&stop);
    if(mode==DNS_PROXY)settings(PROXY);
    *out=(vr_catalog_addresses){.count=1};out->addresses[0].family=4;
    assert(inet_pton(AF_INET,"8.8.8.8",out->addresses[0].bytes)==1);return true;
}
rss_wire_outcome __wrap_vr_youtube_direct_rss_transport(const vr_youtube_subscription_intent *intent,
    const struct sockaddr_storage *addrs,size_t n,int64_t deadline,const atomic_bool *cancel,
    const char *ua,bool (*probe)(void *),void *ctx,vr_source_provider_delivery *reply,unsigned char **body){
    assert(intent->phase==VR_SUB_RSS&&addrs&&n==1&&deadline>0&&cancel==&stop&&ua&&body&&!*body);
    if(mode==SOCKET_PROXY){settings(PROXY);assert(!probe(ctx));return RSS_HELD;}
    assert(probe(ctx));++wire;
    static const unsigned char atom[]="<feed xmlns='http://www.w3.org/2005/Atom'/>";
    *reply=(vr_source_provider_delivery){.kind=VR_SOURCE_PROVIDER_RSS,.transfer_completed=true,.http_status=200,
        .body=atom,.body_length=sizeof(atom)-1};
    if(mode==ORDER)*reply=(vr_source_provider_delivery){.kind=VR_SOURCE_PROVIDER_RSS,.transfer_completed=true,.http_status=503};
    return RSS_DELIVERY_READY;
}
vr_source_provider_outcome __real_vr_source_provider_decode(const vr_source_provider_delivery *,
    const vr_source_provider_cutoff *,const atomic_bool *,vr_source_provider_feed *,const char **);
vr_source_provider_outcome __wrap_vr_source_provider_decode(const vr_source_provider_delivery *d,
    const vr_source_provider_cutoff *cutoff,const atomic_bool *cancel,vr_source_provider_feed *feed,const char **detail){
    vr_source_provider_outcome outcome=__real_vr_source_provider_decode(d,cutoff,cancel,feed,detail);
    if(mode==PARSE_PROXY&&d->kind==VR_SOURCE_PROVIDER_RSS)settings(PROXY);
    return outcome;
}

static void expect(bool once,vr_subscription_scope_result expected){
    vr_error error={0};
    vr_subscription_scope_result result=vr_subscription_fixture_run(db,&config,&stop,once,&run,&error);
    if(result!=expected){
        fprintf(stderr,"scenario %d status %d expected %d: %s\n",mode,result,expected,error.message);abort();
    }
}
static void precedence(void){
    const char *values[]={NULL,"{}","[\"proxy\"]",PROXY,"{\"proxy\":\"bad url\"}",
        "{\"proxy\":false}","{\"proxy\":null}","{\"proxy\":\" 　\\t\"}","{\"proxy\":\"\"}"};
    for(size_t i=0;i<sizeof(values)/sizeof(*values);++i){
        reset(EMPTY);config.youtube_proxy="http://proxy.invalid:8080";
        if(values[i])settings(values[i]);
        expect(true,i<5?VR_SUB_SCOPE_PROXY:VR_SUB_SCOPE_READY);
        if(i<5)assert(!snapshots&&!commits&&!flat);
        else assert(run.completed==2&&run.ticks==1&&flat==3&&wire==2);
    }
    reset(EMPTY);config.youtube_proxy="　";
    exec("INSERT INTO app_settings(key,value_json) VALUES ('workflow.global_pause','{\"paused\":\"true\"}')");
    expect(true,VR_SUB_SCOPE_READY);assert(run.completed==2&&run.interval==30&&run.ttl==900);
    reset(EMPTY);exec(PAUSE);expect(true,VR_SUB_SCOPE_PAUSED);assert(!snapshots&&!flat&&run.pauses==1);
}
static void cadence(void){
    reset(EMPTY);config.source_scanner_enabled=false;
    const char *tick[]={"-1","+1"," 16","18446744073709551616","18446744073709551615"};
    const uint64_t intervals[]={30,15,30,30,UINT64_MAX};
    const char *ttl[]={"-1","+900"," 700","9223372036854775808","60"};
    const int64_t seconds[]={60,900,900,900,60};
    for(size_t i=0;i<sizeof(tick)/sizeof(*tick);++i){
        assert(!setenv("YOUTUBE_SOURCE_SCAN_TICK_SECONDS",tick[i],1));
        assert(!setenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS",ttl[i],1));
        expect(true,VR_SUB_SCOPE_SKIPPED);assert(run.interval==intervals[i]&&run.ttl==seconds[i]&&!snapshots);
    }
    reset(EMPTY);assert(!setenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS","3601",1));
    expect(true,VR_SUB_SCOPE_HELD);assert(!snapshots&&!commits);
    assert(!setenv("YOUTUBE_SOURCE_SCAN_LOCK_TTL_SECONDS","-1",1));
    assert(!setenv("YOUTUBE_SOURCE_SCAN_TICK_SECONDS","+3",1));
    reset(RESIDENT);expect(false,VR_SUB_SCOPE_PAUSED);
    assert(run.interval==15&&run.ttl==60&&waits==16&&snapshots==1&&run.ticks==2);
}
/* The worker has one DB slot: a renewal inside a dedupe or intake transaction
 * cannot succeed. The observer independently checks the durable effects. */
static void intake(enum scenario s){
    reset(s);
    exec("UPDATE youtube_sources SET scan_limit=1 WHERE id='" A "'");
    vr_error e={0};
    vr_subscription_worker *worker=vr_subscription_worker_create(db,&config,&stop,&e);
    vr_youtube_subscription_due *d=NULL;
    assert(worker && vr_subscription_worker_claim_direct(worker,A,60,&d,&e)==VR_SUB_SCOPE_READY);
    vr_youtube_subscription_item items[501]={0};
    for(unsigned i=0;i<501;++i)assert(snprintf(items[i].id,sizeof(items[i].id),"beat%07u",i)==11);
    assert(vr_subscription_worker_flat_attempt(worker,d,VR_SUB_PRIMARY,true,items,501,&e));
    char *json=NULL;size_t len=0;
    vr_youtube_subscription_finish_outcome outcome=vr_subscription_worker_finish(worker,d,&json,&len,&e);
    if(s==INTAKE_SLOW){
        assert(outcome==VR_SUB_FINISH_SUCCEEDED && json && len && dedupe_pages==2 && renews==3);
        truth("SELECT total_scan_count=1 AND last_scan_created_count=1 AND scan_lock_owner IS NULL" FIRST);
        truth("SELECT count(*)=1 AND min(source_id)='beat0000000' FROM ingested_videos WHERE source_id LIKE 'beat%'");
        free(json);json=NULL;
    }else{
        assert(outcome==VR_SUB_FINISH_HELD && !json && !len && dedupe_pages==1);
        assert(renews==(s==INTAKE_STOP?0U:1U) && commits==(s==INTAKE_ACK?2U:1U));
        truth("SELECT last_scan_finished_at IS NULL AND scan_lock_owner IS NOT NULL" FIRST);
        if(s==INTAKE_LOST)truth("SELECT scan_lock_owner='replacement'" FIRST);
        truth("SELECT count(*)=0 FROM ingested_videos WHERE source_id LIKE 'beat%'");
    }
    unsigned writes=commits;
    atomic_store(&stop,false);
    assert(vr_subscription_worker_finish(worker,d,&json,&len,&e)==VR_SUB_FINISH_HELD && commits==writes);
    vr_youtube_subscription_free(d);
    vr_subscription_worker_destroy(worker);
}
int main(void){
    const char *url=getenv("VR_RSS_FIXTURE_DB");assert(url&&getenv("YOUTUBE_USER_AGENT"));
    vr_error error={0};atomic_init(&stop,false);
    assert(vr_db_pool_open(url,1,2,&observer,&error));
    truth("SELECT current_setting('server_version_num')::int BETWEEN 180000 AND 189999 AND inet_server_addr() IS NULL");
    assert(vr_db_pool_open(url,1,2,&db,&error));
    vr_db_result *r=NULL;
    assert(vr_db_query_params(db,"SET default_transaction_isolation='repeatable read'",0,NULL,&r,&error));
    vr_db_result_free(r);precedence();cadence();
    reset(ORDER);expect(true,VR_SUB_SCOPE_READY);
    assert(snapshots==1&&flat==3&&dns==1&&wire==1&&run.failed==1&&run.completed==1&&!waits);
    truth("SELECT total_failed_scan_count=1 AND scan_lock_owner IS NULL" FIRST);
    truth("SELECT total_scan_count=1 AND last_scan_created_count=1" SECOND);
    reset(LIST_BUSY);expect(true,VR_SUB_SCOPE_READY);assert(run.skipped==1&&run.completed==1&&flat==2);
    truth("SELECT scan_lock_owner='other' AND last_scan_started_at IS NULL" FIRST);
    reset(LIST_PROXY);expect(true,VR_SUB_SCOPE_PROXY);assert(snapshots==1&&!flat&&!commits);
    reset(LIST_PAUSE);expect(true,VR_SUB_SCOPE_PAUSED);assert(snapshots==1&&!flat&&!commits);
    reset(LIST_STOP);expect(true,VR_SUB_SCOPE_HELD);assert(snapshots==1&&!flat&&!commits);
    reset(CLAIM_STOP);expect(true,VR_SUB_SCOPE_HELD);assert(snapshots==1&&!flat&&!commits);
    truth("SELECT bool_and(last_scan_started_at IS NULL) FROM youtube_sources");
    reset(SCOPE_ERROR);expect(false,VR_SUB_SCOPE_ERROR);assert(snapshots==1&&!flat&&!commits&&!waits);
    truth("SELECT bool_and(last_scan_started_at IS NULL) FROM youtube_sources");
    reset(PAUSE_NEXT);expect(true,VR_SUB_SCOPE_PAUSED);assert(run.completed==1&&flat==1&&run.pauses==1);
    reset(MODE_NEXT);expect(true,VR_SUB_SCOPE_PROXY);assert(run.completed==1&&flat==1);
    truth("SELECT last_scan_started_at IS NULL" SECOND);
    for(enum scenario s=FLAT_HOLD;s<=FINISH_ACK;++s){
        reset(s);expect(false,VR_SUB_SCOPE_HELD);
        assert(!run.ticks&&!run.completed&&!run.failed&&!waits&&snapshots==1&&flat==(s==CLAIM_ACK?0U:1U));
        truth("SELECT last_scan_started_at IS NULL AND scan_lock_owner IS NULL" SECOND);
        if(s==FINISH_ACK){
            truth("SELECT total_scan_count=1 AND scan_lock_owner IS NULL" FIRST);
        }else{
            truth("SELECT last_scan_finished_at IS NULL AND scan_lock_owner IS NOT NULL AND "
                  "isfinite(scan_lock_until) AND total_failed_scan_count=0 AND total_scan_count=0" FIRST);
        }
        if(s<=LEASE_LOST||s==CLAIM_ACK||s==RENEW_ACK)assert(!dns&&!wire);
        if(s==DNS_PROXY||s==SOCKET_PROXY)assert(dns==1&&!wire);
        if(s==PARSE_PROXY)assert(wire==1);
        if(s==RENEW_ACK)assert(renews==1);
        if(s==CLAIM_ACK)truth("SELECT scan_lock_owner::uuid IS NOT NULL AND scan_lock_until>now()" FIRST);
        if(s==ITEM_ACK)truth("SELECT count(*)=2 FROM tasks");
        if(s<ITEM_ACK)truth("SELECT count(*)=1 FROM tasks");
    }
    for(enum scenario s=INTAKE_STOP;s<=INTAKE_SLOW;++s)intake(s);
    vr_db_pool_close(db);vr_db_pool_close(observer);
    puts("subscription owner PG18: ordered one-shot, cadence, settings races, intake renewals, cancellation and lost ACKs passed");
    return 0;
}
