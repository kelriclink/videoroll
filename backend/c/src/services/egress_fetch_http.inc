/* Keep each blocking libc lookup in its DNS slot even if the HTTP request
 * expires. The resolver owns only copied input, its result and a reference. */
#define EGRESS_DNS_LIMIT 16U
static atomic_uint egress_dns_inflight;

typedef struct {
    atomic_uint references;
    atomic_bool done;
    char host[VR_EGRESS_HOST_LIMIT+1U];
    char service[6];
    unsigned status;
    const char *detail;
    size_t count;
    struct sockaddr_storage addresses[VR_EGRESS_ADDRESS_LIMIT];
} egress_dns_lookup;

static void dns_unref(egress_dns_lookup *q) {
    if (atomic_fetch_sub(&q->references,1U)==1U) free(q);
}

static void *resolve_worker(void *opaque) {
    egress_dns_lookup *q=opaque;
    struct addrinfo hints={.ai_family=AF_UNSPEC,.ai_socktype=SOCK_STREAM,.ai_flags=AI_NUMERICSERV};
    struct addrinfo *results=NULL;
    int rc=getaddrinfo(q->host,q->service,&hints,&results);
    if(rc!=0){q->status=403U;q->detail="egress DNS resolution failed";}
    for(struct addrinfo *a=results; !q->status && a; a=a->ai_next){
        if(!a->ai_addr||!((a->ai_family==AF_INET&&a->ai_addrlen==sizeof(struct sockaddr_in))||
                         (a->ai_family==AF_INET6&&a->ai_addrlen==sizeof(struct sockaddr_in6)))){
            q->status=403U;q->detail="egress DNS returned an invalid address";break;
        }
        struct sockaddr_storage address={0};
        memcpy(&address,a->ai_addr,a->ai_addrlen);
        bool duplicate=false;
        for(size_t i=0;i<q->count;++i)if(same_peer(&address,&q->addresses[i])){duplicate=true;break;}
        if(duplicate)continue;
        if(q->count==VR_EGRESS_ADDRESS_LIMIT){
            q->status=403U;q->detail="egress DNS returned too many addresses";break;
        }
        q->addresses[q->count++]=address;
    }
    if(results)freeaddrinfo(results);
    if(!q->status&&!q->count){q->status=403U;q->detail="egress DNS resolution returned no addresses";}
    atomic_store(&q->done,true);
    dns_unref(q);
    atomic_fetch_sub(&egress_dns_inflight,1U);
    return NULL;
}

static bool dns_wait(vr_egress_lifecycle *life,const atomic_bool *cancel,vr_egress_fetch_error *e){
    if((cancel&&atomic_load(cancel))||!alive(life,e))return false;
    const struct timespec delay={.tv_nsec=20000000L};
    (void)nanosleep(&delay,NULL);
    return true;
}

static bool resolve_hop(vr_egress_lifecycle *life,const vr_egress_hop_view *view,
                        const atomic_bool *cancel,vr_egress_fetch_error *e){
    if(view->target->literal)return vr_egress_lifecycle_answers(life,view->hop,NULL,0U,e);
    for(;;){
        if((cancel&&atomic_load(cancel))||!alive(life,e))return failed(life,e);
        unsigned slots=atomic_load(&egress_dns_inflight);
        if(slots<EGRESS_DNS_LIMIT){
            if(atomic_compare_exchange_weak(&egress_dns_inflight,&slots,slots+1U))break;
        }else if(!dns_wait(life,cancel,e))return failed(life,e);
    }
    egress_dns_lookup *q=calloc(1,sizeof(*q));
    if(!q)goto no_worker;
    atomic_init(&q->references,2U);
    atomic_init(&q->done,false);
    memcpy(q->host,view->target->host,sizeof(q->host));
    (void)snprintf(q->service,sizeof(q->service),"%u",(unsigned)view->target->port);
    pthread_attr_t attr;
    pthread_t thread;
    int rc=pthread_attr_init(&attr);
    if(rc==0){
        rc=pthread_attr_setdetachstate(&attr,PTHREAD_CREATE_DETACHED);
        if(rc==0)rc=pthread_create(&thread,&attr,resolve_worker,q);
        (void)pthread_attr_destroy(&attr);
    }
    if(rc!=0){free(q);goto no_worker;}
    while(!atomic_load(&q->done)){
        if(!dns_wait(life,cancel,e)){dns_unref(q);return failed(life,e);}
    }
    /* Validate the complete result before allowing the single pinned dial. */
    bool ok=(cancel&&atomic_load(cancel))?failed(life,e):q->status?
        fail(life,e,q->status,q->detail):
        vr_egress_lifecycle_answers(life,view->hop,q->addresses,q->count,e);
    dns_unref(q);
    return ok;
no_worker:
    atomic_fetch_sub(&egress_dns_inflight,1U);
    return failed(life,e);
}

bool vr_egress_fetch_http(const char *raw,size_t n,const atomic_bool *cancel,
                          char **out,vr_egress_fetch_error *e){
    if(!out||*out)return failed(NULL,e);
    vr_egress_lifecycle *life=NULL;
    if(!begin_core(raw,n,&life,e))return false;
    life->bare_response=true;
    bool ok=false;
    if(!vr_curl_runtime_init(NULL))goto done;
    while(vr_egress_lifecycle_state(life)==VR_EGRESS_LIFE_NEEDS_ANSWERS){
        vr_egress_hop_view view;
        if((cancel&&atomic_load(cancel))||!vr_egress_lifecycle_hop(life,&view,e)||
           !resolve_hop(life,&view,cancel,e)||!vr_egress_lifecycle_hop(life,&view,e)||
           !exchange(life,&view,cancel,e))goto done;
    }
    if(!cancel||!atomic_load(cancel))ok=vr_egress_lifecycle_take(life,out,e);
done:
    if(!ok)(void)failed(life,e);
    vr_egress_lifecycle_free(life);
    return ok;
}
