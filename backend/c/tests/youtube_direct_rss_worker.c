#include "youtube_subscription_startup.h"
#include "youtube_direct_rss_transport.h"
#include "videoroll/catalog_dns.h"
#include <assert.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define UUID "279f5128-211d-4bc7-9e29-50bbe63b2c31"
#define ROW " WHERE id='" UUID "'"
#define CHANNEL "UC0123456789012345678901"
#define PLAYLIST "PL01234567890123456789012345678901"
#define FEED "https://www.youtube.com/feeds/videos.xml?"
static vr_db_pool *db;
static atomic_bool stop;
static unsigned dns_calls,wire_calls,parse_calls;
static const char *url;
enum scenario {GOOD,EMPTY,BAD_XML,HTTP_FAIL,DNS_FAIL,DNS_PRIVATE,DNS_SHAPE,LOST_DNS,EXPIRE_SOCKET,CHANGE_MODE,LOST_WIRE,LOST_PARSE,CANCEL_WIRE};
static enum scenario scenario;
static vr_db_result *sql(const char *statement,const char *value){
    vr_error e={0};vr_db_result *r=NULL;
    if(!vr_db_query_params(db,statement,value?1:0,value?(const char *const[]){value}:NULL,&r,&e)){
        fprintf(stderr,"fixture SQL failed: %s (%s)\n",statement,e.message);abort();
    }
    return r;
}
static void exec(const char *statement){vr_db_result_free(sql(statement,NULL));}
static void truth(const char *statement){
    vr_db_result *r=sql(statement,NULL);
    const char *value=vr_db_result_rows(r)==1U?vr_db_result_value(r,0,0,NULL):NULL;
    if(!value||strcmp(value,"t")){
        fprintf(stderr,"fixture assertion failed: %s (got %s)\n",statement,value?value:"none");abort();
    }
    vr_db_result_free(r);
}
static void settings(const char *value){
    if(!value)exec("DELETE FROM app_settings WHERE key='youtube.settings'");
    else vr_db_result_free(sql("INSERT INTO app_settings(key,value_json) VALUES ('youtube.settings',$1::jsonb) "
        "ON CONFLICT (key) DO UPDATE SET value_json=excluded.value_json",value));
}
bool __wrap_vr_catalog_dns_resolve(const char *host,uint16_t port,const atomic_bool *cancel,vr_catalog_addresses *out){
    ++dns_calls;assert(!strcmp(host,"www.youtube.com")&&port==443U&&cancel==&stop);
    *out=(vr_catalog_addresses){0};
    if(scenario==DNS_FAIL){out->result=VR_CATALOG_DNS_FAILED;return true;}
    if(scenario==DNS_SHAPE){out->count=VR_CATALOG_DNS_MAX+1U;return true;}
    if(scenario==LOST_DNS)exec("UPDATE youtube_sources SET scan_lock_owner='replacement'" ROW);
    out->count=1;out->addresses[0].family=4;
    assert(inet_pton(AF_INET,scenario==DNS_PRIVATE?"127.0.0.1":"8.8.8.8",out->addresses[0].bytes)==1);
    return true;
}
rss_wire_outcome __wrap_vr_youtube_direct_rss_transport(const vr_youtube_subscription_intent *in,
    const struct sockaddr_storage *addrs,size_t n,int64_t deadline,const atomic_bool *cancel,
    const char *ua,bool (*probe)(void *),void *context,vr_source_provider_delivery *reply,unsigned char **body){
    static const char atom[]="<feed xmlns='http://www.w3.org/2005/Atom' xmlns:yt='http://www.youtube.com/xml/schemas/2015'>"
        "<entry><yt:videoId>Abc0123_xyz</yt:videoId><published>2025-01-01T00:00:00Z</published></entry></feed>";
    ++wire_calls;assert(in->phase==VR_SUB_RSS&&!strcmp(in->derived_url,url));
    assert(n==1U&&addrs[0].ss_family==AF_INET&&deadline>0&&cancel==&stop&&probe&&body&&!*body);
    assert(ua&&!strcmp(ua,"vr-rss-fixture"));
    if(scenario==EXPIRE_SOCKET)exec("UPDATE youtube_sources SET scan_lock_until=now()-interval '1 second'" ROW);
    if(scenario==CHANGE_MODE)settings("{\"proxy\":\"http://proxy.invalid:8080\"}");
    if(scenario==EXPIRE_SOCKET||scenario==CHANGE_MODE){assert(!probe(context));return RSS_HELD;}
    assert(probe(context));
    if(scenario==LOST_WIRE)exec("UPDATE youtube_sources SET enabled=false" ROW);
    if(scenario==CANCEL_WIRE)atomic_store(&stop,true);
    const char *raw=scenario==EMPTY?"<feed xmlns='http://www.w3.org/2005/Atom'/>":scenario==BAD_XML?"<feed broken":atom;
    *reply=(vr_source_provider_delivery){.kind=VR_SOURCE_PROVIDER_RSS,.transfer_completed=true,
        .http_status=scenario==HTTP_FAIL?503U:200U,.body=(const unsigned char *)raw,.body_length=strlen(raw)};
    return RSS_DELIVERY_READY;
}
vr_source_provider_outcome __real_vr_source_provider_decode(const vr_source_provider_delivery *,
    const vr_source_provider_cutoff *,const atomic_bool *,vr_source_provider_feed *,const char **);
vr_source_provider_outcome __wrap_vr_source_provider_decode(const vr_source_provider_delivery *delivery,
    const vr_source_provider_cutoff *cutoff,const atomic_bool *cancel,vr_source_provider_feed *feed,const char **detail){
    ++parse_calls;assert(delivery->kind==VR_SOURCE_PROVIDER_RSS&&cancel==&stop&&!cutoff);
    vr_source_provider_outcome result=__real_vr_source_provider_decode(delivery,cutoff,cancel,feed,detail);
    if(scenario==LOST_PARSE)exec("UPDATE youtube_sources SET source_id='UC9876543210987654321098'" ROW);
    return result;
}
static vr_youtube_subscription_due *claim(vr_subscription_worker *worker,bool playlist){
    vr_error e={0};vr_youtube_subscription_due *d=NULL;vr_youtube_subscription_ids ids={0};
    atomic_store(&stop,false);dns_calls=wire_calls=parse_calls=0;
    exec("DELETE FROM youtube_sources" ROW);
    exec(playlist?"INSERT INTO youtube_sources(id,source_type,source_id,auto_process) VALUES ('" UUID "','playlist','" PLAYLIST "',false)":
        "INSERT INTO youtube_sources(id,source_type,source_id,source_url,auto_process) VALUES ('" UUID "','channel','" CHANNEL "','https://m.youtube.com/ignored',false)");
    assert(vr_subscription_worker_list(worker,&ids,&e)==VR_SUB_DUE_READY&&ids.count==1U&&!strcmp(ids.ids[0],UUID));
    vr_youtube_subscription_ids_clear(&ids);
    vr_youtube_subscription_result result=vr_subscription_worker_claim(worker,UUID,60,&d,&e);
    if(result!=VR_SUB_DUE_READY)fprintf(stderr,"fixture claim failed (%d): %s\n",result,e.message);
    assert(result==VR_SUB_DUE_READY&&d);
    url=playlist?FEED "playlist_id=" PLAYLIST:FEED "channel_id=" CHANNEL;
    return d;
}
static void flat(vr_subscription_worker *worker,vr_youtube_subscription_due *d,bool playlist,bool success){
    vr_error e={0};vr_youtube_subscription_intent view={0};
    assert(vr_subscription_worker_flat_attempt(worker,d,VR_SUB_PRIMARY,success,NULL,0,&e));
    if(!playlist){
        assert(vr_subscription_worker_view(worker,d,&view)&&view.phase==VR_SUB_SHORTS);
        assert(vr_subscription_worker_flat_attempt(worker,d,VR_SUB_SHORTS,success,NULL,0,&e));
    }
    assert(vr_subscription_worker_view(worker,d,&view)&&view.phase==VR_SUB_RSS&&!strcmp(view.derived_url,url));
}
static void finish(vr_subscription_worker *worker,vr_youtube_subscription_due *d,vr_youtube_subscription_finish_outcome expected){
    vr_error e={0};char *json=NULL;size_t len=0;
    vr_youtube_subscription_finish_outcome result=vr_subscription_worker_finish(worker,d,&json,&len,&e);
    if(result!=expected)fprintf(stderr,"fixture finish mismatch: %d vs %d (%s)\n",result,expected,e.message);
    assert(result==expected);
    assert(expected==VR_SUB_FINISH_SUCCEEDED?(json&&len&&strstr(json,UUID)):(!json&&!len));
    free(json);
}
int main(void){
    assert(getenv("VR_RSS_FIXTURE_DB")&&getenv("YOUTUBE_USER_AGENT"));
    vr_error e={0};atomic_init(&stop,false);
    assert(vr_db_pool_open(getenv("VR_RSS_FIXTURE_DB"),1,2,&db,&e));
    truth("SELECT current_setting('server_version_num')::int BETWEEN 180000 AND 189999 AND inet_server_addr() IS NULL");
    vr_config config={0};assert(!vr_subscription_worker_create(db,&config,&stop,&e));
    config.source_scanner_enabled=true;
    vr_subscription_worker *worker=vr_subscription_worker_create(db,&config,&stop,&e);
    config.youtube_proxy="http://proxy.invalid:8080";
    vr_subscription_worker *fallback=vr_subscription_worker_create(db,&config,&stop,&e);
    assert(worker&&fallback);
    vr_youtube_subscription_due *d=claim(worker,false),*draft=NULL;
    vr_youtube_subscription_gate gate={true,true};vr_youtube_subscription_intent view={0};
    assert(vr_youtube_subscription_due_claim(db,&gate,UUID,60,&stop,&draft,&e)==VR_SUB_DUE_HELD&&!draft);
    assert(!vr_youtube_subscription_view(d,&view)&&!vr_subscription_worker_view(fallback,d,&view));
    assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&!dns_calls);
    flat(worker,d,false,false);settings(NULL);scenario=GOOD;
    assert(vr_subscription_worker_execute_direct_rss(fallback,d,&e)==VR_SOURCE_PROVIDER_HELD&&!dns_calls);
    assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_OK);
    assert(dns_calls==1U&&wire_calls==1U&&parse_calls==1U);
    assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&dns_calls==1U);
    finish(worker,d,VR_SUB_FINISH_SUCCEEDED);finish(worker,d,VR_SUB_FINISH_HELD);
    truth("SELECT scan_lock_owner IS NULL AND last_scan_error IS NULL AND total_scan_count=1 "
        "AND last_scan_discovered_count=1 AND last_scan_created_count=1 FROM youtube_sources" ROW);
    truth("SELECT count(*)=1 FROM tasks");vr_youtube_subscription_free(d);
    d=claim(worker,true);flat(worker,d,true,true);scenario=HTTP_FAIL;
    assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_FAILED);
    finish(worker,d,VR_SUB_FINISH_SUCCEEDED);vr_youtube_subscription_free(d);
    for(enum scenario s=BAD_XML;s<=DNS_FAIL;++s){
        d=claim(worker,true);flat(worker,d,true,false);scenario=s;
        assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_FAILED);
        finish(worker,d,VR_SUB_FINISH_FAILED);
        truth("SELECT scan_lock_owner IS NULL AND total_failed_scan_count=1 "
            "AND last_scan_error='all YouTube feed fetch attempts failed' FROM youtube_sources" ROW);
        vr_youtube_subscription_free(d);
    }
    const char *modes[]={NULL,"{}","{\"proxy\":\"http://proxy.invalid\"}","{\"proxy\":null}",
        "{\"proxy\":false}","{\"proxy\":\" 　\\t\"}","{\"proxy\":\"\"}"};
    for(size_t i=0;i<sizeof(modes)/sizeof(modes[0]);++i){
        settings(modes[i]);d=claim(fallback,true);flat(fallback,d,true,false);scenario=EMPTY;
        if(i<3U){
            assert(vr_subscription_worker_execute_direct_rss(fallback,d,&e)==VR_SOURCE_PROVIDER_HELD&&!dns_calls);
            settings("{\"proxy\":\"\"}");
        }
        assert(vr_subscription_worker_execute_direct_rss(fallback,d,&e)==VR_SOURCE_PROVIDER_OK&&dns_calls==1U);
        finish(fallback,d,VR_SUB_FINISH_SUCCEEDED);vr_youtube_subscription_free(d);
    }
    for(enum scenario s=DNS_PRIVATE;s<=CANCEL_WIRE;++s){
        settings(NULL);d=claim(worker,false);flat(worker,d,false,false);scenario=s;
        assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&dns_calls==1U);
        assert(wire_calls==(s<=LOST_DNS?0U:1U)&&parse_calls==(s==LOST_PARSE?1U:0U));
        assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&dns_calls==1U);
        finish(worker,d,VR_SUB_FINISH_HELD);
        truth("SELECT scan_lock_owner IS NOT NULL AND last_scan_finished_at IS NULL AND total_scan_count=0 FROM youtube_sources" ROW);
        vr_youtube_subscription_free(d);
    }
    const char *before[]={"scan_lock_until='infinity'", "scan_lock_until=now()-interval '1 second'",
        "source_type='channel'","scan_lock_owner='replacement'"};
    for(size_t i=0;i<sizeof(before)/sizeof(before[0]);++i){
        settings(NULL);d=claim(worker,true);flat(worker,d,true,false);
        char statement[256];assert(snprintf(statement,sizeof(statement),"UPDATE youtube_sources SET %s" ROW,before[i])>0);exec(statement);
        assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&!dns_calls);
        finish(worker,d,VR_SUB_FINISH_HELD);vr_youtube_subscription_free(d);
    }
    d=claim(worker,true);const vr_youtube_subscription_item one={.id="Abc0123_xyz"};
    assert(vr_subscription_worker_flat_attempt(worker,d,VR_SUB_PRIMARY,true,&one,1,&e));
    assert(vr_subscription_worker_execute_direct_rss(worker,d,&e)==VR_SOURCE_PROVIDER_HELD&&!dns_calls);
    finish(worker,d,VR_SUB_FINISH_SUCCEEDED);vr_youtube_subscription_free(d);
    truth("SELECT count(*)=1 FROM tasks");
    truth("SELECT last_scan_skipped_duplicates=1 AND last_scan_created_count=0 FROM youtube_sources" ROW);
    vr_subscription_worker_destroy(fallback);vr_subscription_worker_destroy(worker);vr_db_pool_close(db);
    puts("direct RSS worker: PG18 settings, gates, lease races, provider outcomes and durable intake passed");
    return 0;
}
