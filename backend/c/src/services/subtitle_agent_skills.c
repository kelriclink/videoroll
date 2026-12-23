#define _GNU_SOURCE
#include "videoroll/subtitle_agent_skills.h"
#include "videoroll/json.h"
#include "videoroll/management.h"
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <stdio.h>
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include <unicode/ucasemap.h>

#define SKILL_JSON_MAX (4U*1024U*1024U)
#define META_MAX (512U*1024U)
#define REGISTRY_MAX 2048U
#define META_TOTAL_MAX (16U*1024U*1024U)
#define LIST_MAX 4096U
#define FIELD_MAX 256U
#ifndef VR_BUILTIN_SKILLS_SOURCE_ROOT
#define VR_BUILTIN_SKILLS_SOURCE_ROOT "rust/resources/agent-skills"
#endif

typedef struct {const char *s;size_t n;} span;
typedef struct {char *s;size_t n;} owned;
typedef struct {owned name,key;size_t order;} skill_child;
typedef struct {owned value,key;size_t order;bool duplicate;} list_item;
typedef struct {char *data;size_t n,capacity;} buffer;
typedef struct {
    const atomic_bool *cancelled;
    struct timespec deadline;
    size_t metadata_bytes,seen_count;
    owned *seen;
    UCaseMap *casemap;
    buffer output;
} registry;
enum {NAME,DESC,DOMAIN,TRIGGERS,TOOLS,RUNNABLE,MODE,RESOURCES,FIELD_COUNT};
static const char *const field_names[]={"name","description","domain","triggers","allowed_tools","runnable","run_mode","resources"};

static bool active(const registry *r) {
    struct timespec now;
    return (!r->cancelled || !atomic_load(r->cancelled)) &&
        clock_gettime(CLOCK_MONOTONIC,&now)==0 &&
        (now.tv_sec<r->deadline.tv_sec ||
         (now.tv_sec==r->deadline.tv_sec && now.tv_nsec<=r->deadline.tv_nsec));
}
static span literal(const char *s) {return (span){s,strlen(s)};}
static bool equal(span a,span b) {return a.n==b.n && !memcmp(a.s,b.s,a.n);}
static int compare(owned a,owned b) {
    size_t n=a.n<b.n?a.n:b.n;int cmp=memcmp(a.s,b.s,n);
    return cmp?cmp:a.n<b.n?-1:a.n>b.n?1:0;
}
static void trim(span *s) {
    size_t start=0,n=0;
    if (vr_management_trim_unicode_space(s->s,s->n,&start,&n)) {s->s+=start;s->n=n;}
}
static size_t take_chars(span s,int limit) {
    int32_t i=0;
    for (int count=0;i<(int32_t)s.n && count<limit;count++) {
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if (cp<0) break;
    }
    return (size_t)i;
}
static bool utf8_valid(span s) {
    for (int32_t i=0;i<(int32_t)s.n;) {
        UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if (cp<0) return false;
    }
    return true;
}
static owned lossy(const char *raw) {
    size_t n=strlen(raw);
    if (n>INT32_MAX || n>(SIZE_MAX-1U)/3U) return (owned){0};
    char *out=malloc(n*3+1);
    if (!out) return (owned){0};
    size_t len=0;
    for (int32_t i=0;i<(int32_t)n;) {
        int32_t start=i;UChar32 cp;
        U8_NEXT((const uint8_t *)raw,i,(int32_t)n,cp);
        if (cp<0) {memcpy(out+len,"\xef\xbf\xbd",3);len+=3;}
        else {size_t bytes=(size_t)(i-start);memcpy(out+len,raw+start,bytes);len+=bytes;}
    }
    out[len]='\0';return (owned){out,len};
}
static owned lowercase(registry *r,span s) {
    UErrorCode error=U_ZERO_ERROR;
    int32_t len=ucasemap_utf8ToLower(r->casemap,NULL,0,s.s,(int32_t)s.n,&error);
    if (error!=U_BUFFER_OVERFLOW_ERROR && U_FAILURE(error)) return (owned){0};
    char *out=malloc((size_t)len+1);
    if (!out) return (owned){0};
    error=U_ZERO_ERROR;
    len=ucasemap_utf8ToLower(r->casemap,out,len+1,s.s,(int32_t)s.n,&error);
    if (U_FAILURE(error)) {free(out);return (owned){0};}
    out[len]='\0';return (owned){out,(size_t)len};
}
static owned normalized(span s) {
    char *out=malloc(s.n+1);size_t n=0;bool gap=false;
    if (!out) return (owned){0};
    for (int32_t i=0;i<(int32_t)s.n;) {
        int32_t start=i;UChar32 cp;U8_NEXT((const uint8_t *)s.s,i,(int32_t)s.n,cp);
        if (cp<0) {free(out);return (owned){0};}
        if (u_isUWhiteSpace(cp)) {if (n) gap=true;continue;}
        if (gap) {out[n++]=' ';gap=false;}
        size_t bytes=(size_t)(i-start);memcpy(out+n,s.s+start,bytes);n+=bytes;
    }
    out[n]='\0';return (owned){out,n};
}
static int compare_list(const void *a,const void *b) {
    const list_item *x=a,*y=b;
    int cmp=compare(x->key,y->key);
    return cmp?cmp:x->order<y->order?-1:x->order>y->order?1:0;
}
static int compare_order(const void *a,const void *b) {
    const list_item *x=a,*y=b;
    return x->order<y->order?-1:x->order>y->order?1:0;
}
static bool add_list(registry *r,list_item *items,size_t *n,span raw) {
    if (*n>=LIST_MAX || !active(r)) return false;
    owned v=normalized(raw);
    if (!v.s) return false;
    if (!v.n) {free(v.s);return true;}
    owned key=lowercase(r,(span){v.s,v.n});
    if (!key.s) {free(v.s);return false;}
    items[*n]=(list_item){v,key,*n,false};++*n;return true;
}
static bool set_list(registry *r,vr_json_document *out,const char *key,
                     const vr_json_document *data,vr_json_value raw,size_t max,vr_error *e) {
    list_item *items=calloc(LIST_MAX,sizeof(*items));size_t count=0;bool okay=items!=NULL;
    if (!okay) return false;
    if (vr_json_value_is_array(data,raw)) {
        size_t n=vr_json_value_size(data,raw);
        if (n>LIST_MAX) okay=false;
        for (size_t i=0;okay && i<n;i++) {
            span s;
            if (vr_json_value_is_string(data,vr_json_array_get_value(data,raw,i),&s.s,&s.n))
                okay=add_list(r,items,&count,s);
        }
    } else {
        span s;
        if (vr_json_value_is_string(data,raw,&s.s,&s.n)) {
            size_t start=0;
            for (size_t i=0;okay && i<=s.n;i++) {
                if (i==s.n || s.s[i]==',' || s.s[i]=='\n') {
                    okay=add_list(r,items,&count,(span){s.s+start,i-start});start=i+1;
                }
            }
        }
    }
    if (okay) {
        qsort(items,count,sizeof(*items),compare_list);
        for (size_t i=1;i<count;i++)
            if (!compare(items[i-1].key,items[i].key)) items[i].duplicate=true;
        qsort(items,count,sizeof(*items),compare_order);
        const char **values=calloc(count?count:1,sizeof(*values));
        size_t *lengths=calloc(count?count:1,sizeof(*lengths));
        if (!values || !lengths) okay=false;
        else {
            size_t used=0;
            for (size_t i=0;i<count && used<max;i++) if (!items[i].duplicate) {
                values[used]=items[i].value.s;
                lengths[used++]=take_chars((span){items[i].value.s,items[i].value.n},120);
            }
            okay=vr_json_object_set_string_array(out,key,values,lengths,used,e);
        }
        free(values);free(lengths);
    }
    for (size_t i=0;i<count;i++) {free(items[i].value.s);free(items[i].key.s);}
    free(items);return okay;
}
static bool append(buffer *b,const char *s,size_t n) {
    if (n>SKILL_JSON_MAX-b->n) return false;
    size_t need=b->n+n+1;
    if (need>b->capacity) {
        size_t cap=b->capacity?b->capacity:256;
        while (cap<need) {
            if (cap>SKILL_JSON_MAX/2U) {cap=SKILL_JSON_MAX+1U;break;}
            cap*=2;
        }
        char *p=realloc(b->data,cap);
        if (!p) return false;
        b->data=p;b->capacity=cap;
    }
    memcpy(b->data+b->n,s,n);b->n+=n;b->data[b->n]='\0';return true;
}
static bool inside(const char *root,const char *path) {
    size_t n=strlen(root);
    if (!strcmp(root,path)) return true;
    return n==1 && root[0]=='/'?path[0]=='/':!strncmp(root,path,n) && path[n]=='/';
}
static char *join(const char *root,span child) {
    if (memchr(child.s,0,child.n)) return NULL;
    if (child.n && child.s[0]=='/') return strndup(child.s,child.n);
    size_t n=strlen(root);
    if (n>SIZE_MAX-child.n-2) return NULL;
    char *p=malloc(n+child.n+2);
    if (!p) return NULL;
    memcpy(p,root,n);
    if (n && root[n-1]!='/') p[n++]='/';
    memcpy(p+n,child.s,child.n);p[n+child.n]='\0';return p;
}
/* Pin root and traverse a canonical relative path without symlinks at each
 * component. realpath containment alone is susceptible to replacement races. */
static int open_inside(int rootfd,const char *root,const char *canonical,int flags) {
    if (!inside(root,canonical)) return -1;
    const char *relative=canonical+strlen(root);
    while (*relative=='/') relative++;
    if (!*relative) return fcntl(rootfd,F_DUPFD_CLOEXEC,3);
    char *path=strdup(relative);
    int held=fcntl(rootfd,F_DUPFD_CLOEXEC,3);
    if (!path || held<0) {free(path);if (held>=0) close(held);return -1;}
    char *p=path;
    for (;;) {
        char *slash=strchr(p,'/');
        if (slash) *slash='\0';
        if (!*p || !strcmp(p,".") || !strcmp(p,"..")) {close(held);held=-1;break;}
        int next=openat(held,p,(slash?(O_RDONLY|O_DIRECTORY):flags)|O_NOFOLLOW|O_CLOEXEC);
        close(held);held=next;
        if (held<0 || !slash) break;
        p=slash+1;
    }
    free(path);return held;
}
/* 0 absent/nonregular, -1 unsafe/invalid, -2 budget, 1 loaded.
 * Only bounded regular metadata files inside configured root are read. */
static int read_meta(registry *r,int rootfd,const char *root,const char *child,
                     const char *name,char **bytes,size_t *length) {
    *bytes=NULL;*length=0;
    char *path=join(child,literal(name));
    if (!path) return -1;
    char *canonical=realpath(path,NULL);free(path);
    if (!canonical) return 0;
    if (!inside(root,canonical)) {free(canonical);return -1;}
    /* Open metadata O_PATH first. Refuse devices/FIFOs/sockets without an
     * ordinary open, and reopen the pinned regular inode via trusted procfs
     * fd link rather than racing a second caller-controlled pathname. */
    int probe=open_inside(rootfd,root,canonical,O_PATH);free(canonical);
    if (probe<0) return -1;
    struct stat st;
    if (fstat(probe,&st)!=0) {close(probe);return -1;}
    if (!S_ISREG(st.st_mode)) {close(probe);return 0;}
    if (st.st_size<0 || (uint64_t)st.st_size>META_MAX) {close(probe);return -1;}
    char pinned[64];
    (void)snprintf(pinned,sizeof(pinned),"/proc/self/fd/%d",probe);
    int fd=open(pinned,O_RDONLY|O_NONBLOCK|O_CLOEXEC);
    close(probe);
    if (fd<0) return -1;
    char *data=malloc(META_MAX+2U);
    if (!data) {close(fd);return -2;}
    size_t n=0;int result=1;
    while (n<=META_MAX) {
        if (!active(r)) {result=-2;break;}
        ssize_t got=read(fd,data+n,META_MAX+1U-n);
        if (got<0 && errno==EINTR) continue;
        if (got<0) {result=-1;break;}
        if (!got) break;
        n+=(size_t)got;
    }
    close(fd);
    if (n>META_TOTAL_MAX-r->metadata_bytes) result=-2;
    else {r->metadata_bytes+=n;if (n>META_MAX && result!=-2) result=-1;}
    if (result!=1) {free(data);return result;}
    data[n]='\0';*bytes=data;*length=n;return 1;
}
static int field_id(span s) {
    for (int i=0;i<FIELD_COUNT;i++) if (equal(s,literal(field_names[i]))) return i;
    return -1;
}
typedef struct {bool set,array;span scalar,items[256];size_t count;} md_field;
/* Preserve actual Rust metadata parser: lines AFTER first closing newline---
 * delimiter. Not a YAML parser; never executes any text. */
static bool markdown(const char *raw,size_t n,vr_json_document **out,vr_error *e) {
    md_field slots[FIELD_COUNT]={0};
    if (!utf8_valid((span){raw,n})) return false;
    if (n>=4 && !memcmp(raw,"---\n",4)) {
        const char *delimiter=memmem(raw+4,n-4,"\n---",4);
        if (delimiter) {
            size_t offset=(size_t)(delimiter-raw)+4;int current=-1;
            for (int lines=0;offset<n && lines<256;lines++) {
                const char *end=memchr(raw+offset,'\n',n-offset);
                size_t len=end?(size_t)(end-(raw+offset)):n-offset;
                span line={raw+offset,len},clean=line;trim(&clean);
                if (clean.n>=2 && !memcmp(clean.s,"- ",2)) {
                    if (current>=0 && slots[current].array && slots[current].count<256) {
                        span s={clean.s+2,clean.n-2};trim(&s);
                        slots[current].items[slots[current].count++]=s;
                    }
                } else {
                    const char *colon=memchr(line.s,':',line.n);
                    if (colon) {
                        span k={line.s,(size_t)(colon-line.s)},v={colon+1,line.n-(size_t)(colon+1-line.s)};
                        trim(&k);trim(&v);
                        if (k.n) {
                            current=field_id(k);
                            if (current>=0) slots[current]=(md_field){.set=true,.array=v.n==0,.scalar=v};
                        }
                    }
                }
                if (!end) break;
                offset+=len+1;
            }
        }
    }
    vr_json_document *doc=NULL;
    if (!vr_json_parse("{}",2,META_MAX,&doc,e)) return false;
    bool okay=true;
    for (int i=0;i<FIELD_COUNT && okay;i++) if (slots[i].set) {
        if (slots[i].array) {
            const char *items[256];size_t lengths[256];
            for (size_t j=0;j<slots[i].count;j++) {items[j]=slots[i].items[j].s;lengths[j]=slots[i].items[j].n;}
            okay=vr_json_object_set_string_array(doc,field_names[i],items,lengths,slots[i].count,e);
        } else okay=vr_json_object_set_string(doc,field_names[i],slots[i].scalar.s,slots[i].scalar.n,e);
    }
    char *json=NULL;size_t length;
    okay=okay && vr_json_write(doc,&json,&length,e) && vr_json_parse(json,length,META_MAX,out,e);
    free(json);vr_json_document_free(doc);return okay;
}
static vr_json_value last_field(const vr_json_document *d,vr_json_value obj,const char *name) {
    vr_json_value found=NULL;
    size_t n=vr_json_value_size(d,obj);
    if (n>FIELD_MAX) return NULL;
    for (size_t i=0;i<n;i++) {
        span k;vr_json_value v;
        if (!vr_json_object_entry_at(d,obj,i,&k.s,&k.n,&v)) break;
        if (equal(k,literal(name))) found=v;
    }
    return found;
}
static bool values(const vr_json_document *d,vr_json_value out[FIELD_COUNT]) {
    vr_json_value root=vr_json_root_value(d);
    if (!vr_json_value_is_object(d,root)) return false;
    size_t n=vr_json_value_size(d,root);
    if (n>FIELD_MAX) return false;
    for (size_t i=0;i<n;i++) {
        span k;vr_json_value v;
        if (!vr_json_object_entry_at(d,root,i,&k.s,&k.n,&v)) return false;
        int id=field_id(k);if (id>=0) out[id]=v;
    }
    return true;
}
static span text_or(const vr_json_document *d,vr_json_value v,span fallback) {
    span s;return vr_json_value_is_string(d,v,&s.s,&s.n)?s:fallback;
}
/* Reject explicit escaping path references before filesystem lookup. The
 * subsequent realpath + fd walk also handles relative in-tree symlinks.
 * Absolute references must name an in-tree lexical prefix; aliases that
 * only resolve back inside after leaving the tree are deliberately refused. */
static bool resource_path_allowed(const char *child,span path) {
    if (!path.n || memchr(path.s,0,path.n)) return false;
    if (path.s[0]=='/') {
        size_t root_len=strlen(child);
        if (path.n<root_len || memcmp(path.s,child,root_len) ||
            (path.n>root_len && path.s[root_len]!='/' && strcmp(child,"/"))) return false;
        path.s+=root_len;path.n-=root_len;
    }
    size_t depth=0,start=0;
    for (size_t i=0;i<=path.n;i++) if (i==path.n || path.s[i]=='/') {
        span component={path.s+start,i-start};start=i+1;
        if (!component.n || equal(component,literal("."))) continue;
        if (equal(component,literal(".."))) {if (!depth) return false;depth--;}
        else depth++;
    }
    return true;
}
static bool resource_count(registry *r,const vr_json_document *d,vr_json_value list,
                           int rootfd,const char *root,const char *child,size_t *count) {
    *count=0;
    if (!vr_json_value_is_array(d,list)) return true;
    size_t n=vr_json_value_size(d,list);
    if (n>LIST_MAX) return false;
    for (size_t i=0;i<n;i++) {
        if (!active(r)) return false;
        vr_json_value v=vr_json_array_get_value(d,list,i);
        span path=text_or(d,vr_json_value_is_object(d,v)?last_field(d,v,"path"):v,literal(""));
        if (!resource_path_allowed(child,path)) continue;
        char *full=join(child,path);
        char *canonical=full?realpath(full,NULL):NULL;free(full);
        if (!canonical) continue;
        if (inside(child,canonical)) {
            int fd=open_inside(rootfd,root,canonical,O_PATH);
            struct stat st;
            if (fd>=0) {if (fstat(fd,&st)==0 && S_ISREG(st.st_mode)) ++*count;close(fd);}
        }
        free(canonical);
    }
    return true;
}
static bool one(registry *r,int rootfd,const char *root,const char *raw_child,
                const char *source,vr_error *e) {
    char *path=join(root,literal(raw_child));
    char *canonical=path?realpath(path,NULL):NULL;free(path);
    if (!canonical || !inside(root,canonical)) {free(canonical);return true;}
    int dir=open_inside(rootfd,root,canonical,O_RDONLY|O_DIRECTORY);
    if (dir<0) {free(canonical);return true;}
    close(dir);
    char *raw=NULL;size_t n=0;vr_json_document *data=NULL,*out=NULL;
    int loaded=read_meta(r,rootfd,root,canonical,"skill.json",&raw,&n);
    bool md=false;
    if (!loaded) {loaded=read_meta(r,rootfd,root,canonical,"SKILL.md",&raw,&n);md=true;}
    bool okay=loaded!=-2;
    if (loaded!=1) goto done;
    bool parsed=md?markdown(raw,n,&data,e):vr_json_parse(raw,n,META_MAX,&data,e);
    if (!parsed) goto done;
    vr_json_value fields[FIELD_COUNT]={0};
    if (!values(data,fields)) goto done;
    owned fallback=lossy(raw_child),display=lossy(canonical),key={0};
    if (!fallback.s || !display.s) {okay=false;goto row_done;}
    span name=text_or(data,fields[NAME],(span){fallback.s,fallback.n});trim(&name);name.n=take_chars(name,120);
    if (!name.n) goto row_done;
    key=lowercase(r,name);
    if (!key.s) {okay=false;goto row_done;}
    for (size_t i=0;i<r->seen_count;i++) if (!compare(key,r->seen[i])) goto row_done;
    if (r->seen_count>=REGISTRY_MAX) {okay=false;goto row_done;}
    span desc=text_or(data,fields[DESC],literal(""));trim(&desc);desc.n=take_chars(desc,500);
    span mode=text_or(data,fields[MODE],literal("agent_guidance")),mode_trim=mode;trim(&mode_trim);
    if (!mode_trim.n) mode=literal("agent_guidance");
    bool runnable=true;
    (void)vr_json_value_is_bool(data,fields[RUNNABLE],&runnable);
    size_t resources;
    okay=resource_count(r,data,fields[RESOURCES],rootfd,root,canonical,&resources) &&
        vr_json_parse("{}",2,SKILL_JSON_MAX,&out,e) &&
        vr_json_object_set_string(out,"name",name.s,name.n,e) &&
        vr_json_object_set_string(out,"description",desc.s,desc.n,e) &&
        set_list(r,out,"domain",data,fields[DOMAIN],LIST_MAX,e) &&
        set_list(r,out,"triggers",data,fields[TRIGGERS],20,e) &&
        set_list(r,out,"allowed_tools",data,fields[TOOLS],LIST_MAX,e) &&
        vr_json_object_set_bool(out,"runnable",runnable,e) &&
        vr_json_object_set_string(out,"run_mode",mode.s,mode.n,e) &&
        vr_json_object_set_string(out,"source",source,strlen(source),e) &&
        vr_json_object_set_string(out,"path",display.s,display.n,e) &&
        vr_json_object_set_u64(out,"resource_count",resources,e);
    if (okay) {
        char *json=NULL;size_t length;
        okay=vr_json_write(out,&json,&length,e) &&
            (!r->seen_count || append(&r->output,",",1)) && append(&r->output,json,length);
        free(json);
        if (okay) {r->seen[r->seen_count++]=key;key=(owned){0};}
    }
row_done:
    free(fallback.s);free(display.s);free(key.s);
done:
    free(raw);free(canonical);vr_json_document_free(data);vr_json_document_free(out);return okay;
}
static int compare_child(const void *a,const void *b) {
    const skill_child *x=a,*y=b;
    int cmp=compare(x->key,y->key);
    return cmp?cmp:x->order<y->order?-1:x->order>y->order?1:0;
}
static bool scan_root(registry *r,const char *path,const char *source,vr_error *e) {
    char *root=realpath(path,NULL);
    if (!root) return true;
    int slash=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);
    int fd=slash<0?-1:open_inside(slash,"/",root,O_RDONLY|O_DIRECTORY);
    if (slash>=0) close(slash);
    if (fd<0) {free(root);return true;}
    DIR *dir=fdopendir(fd);
    if (!dir) {close(fd);free(root);return true;}
    skill_child *children=calloc(REGISTRY_MAX,sizeof(*children));size_t count=0;
    bool okay=children!=NULL;
    while (okay) {
        if (!active(r)) {okay=false;break;}
        struct dirent *entry=readdir(dir);
        if (!entry) break;
        if (!strcmp(entry->d_name,".") || !strcmp(entry->d_name,"..")) continue;
        if (count>=REGISTRY_MAX) {okay=false;break;}
        skill_child *c=&children[count];c->order=count++;
        c->name=(owned){strdup(entry->d_name),strlen(entry->d_name)};
        owned display=lossy(entry->d_name);
        if (display.s) {c->key=lowercase(r,(span){display.s,display.n});free(display.s);}
        okay=c->name.s && c->key.s;
    }
    if (okay) {
        qsort(children,count,sizeof(*children),compare_child);
        for (size_t i=0;i<count && okay;i++) okay=active(r) && one(r,dirfd(dir),root,children[i].name.s,source,e);
    }
    for (size_t i=0;i<count;i++) {free(children[i].name.s);free(children[i].key.s);}
    free(children);closedir(dir);free(root);return okay;
}
static char *builtin_root(void) {
    const char *env=getenv("VIDEOROLL_AGENT_BUILTIN_SKILLS_DIR");
    if (env) return strdup(env);
    char exe[PATH_MAX];
    ssize_t length=readlink("/proc/self/exe",exe,sizeof(exe)-1);
    if (length>0 && (size_t)length<sizeof(exe)-1) {
        exe[length]='\0';
        char *slash=strrchr(exe,'/');
        if (slash) {*slash='\0';slash=strrchr(exe,'/');}
        if (slash) {
            *slash='\0';
            char *packaged=join(exe,literal("share/agent-skills"));struct stat st;
            if (packaged && stat(packaged,&st)==0 && S_ISDIR(st.st_mode)) return packaged;
            free(packaged);
        }
    }
    return strdup(VR_BUILTIN_SKILLS_SOURCE_ROOT);
}
int vr_subtitle_agent_skills_read(vr_db_pool *db,pthread_mutex_t *config_lane,
                                  const atomic_bool *cancelled,char **response,vr_error *e) {
    *response=NULL;int status=500;
    vr_db_transaction *tx=NULL;vr_db_result *res=NULL;vr_json_document *cfg=NULL;
    if (cancelled && atomic_load(cancelled)) return 503;
    if (!config_lane || pthread_mutex_lock(config_lane)!=0) return 500;
    if (cancelled && atomic_load(cancelled)) {status=503;goto config_done;}
    if (!vr_db_transaction_begin(db,&tx,e) ||
        !vr_db_transaction_query(tx,"SET LOCAL statement_timeout='3000ms'",0,NULL,&res,e)) goto config_done;
    vr_db_result_free(res);res=NULL;
    if (!vr_db_transaction_query(tx,"SELECT COALESCE((SELECT value_json FROM app_settings WHERE key='subtitle.translate'),'{}'::jsonb)::text",
                                 0,NULL,&res,e)) goto config_done;
    size_t length;
    const char *raw=vr_db_result_value(res,0,0,&length);
    if (raw && vr_json_parse(raw,length,SKILL_JSON_MAX,&cfg,e)) status=200;
config_done:
    vr_db_result_free(res);if (tx) vr_db_transaction_rollback(tx);
    (void)pthread_mutex_unlock(config_lane);
    if (status!=200) {vr_json_document_free(cfg);return status;}
    bool builtin=true,user=true;
    (void)vr_json_object_bool(cfg,"rag_agent_builtin_skills_enabled",&builtin);
    (void)vr_json_object_bool(cfg,"rag_agent_user_skills_enabled",&user);
    vr_json_document_free(cfg);
    registry r={.cancelled=cancelled};
    if (clock_gettime(CLOCK_MONOTONIC,&r.deadline)!=0) return 500;
    r.deadline.tv_sec+=10;
    UErrorCode icu=U_ZERO_ERROR;
    r.casemap=ucasemap_open("root",0,&icu);
    r.seen=calloc(REGISTRY_MAX,sizeof(*r.seen));
    char *broot=builtin?builtin_root():NULL;
    const char *uroot=getenv("VIDEOROLL_AGENT_SKILLS_DIR");if (!uroot) uroot="data/agent_skills";
    bool okay=r.seen && U_SUCCESS(icu) && append(&r.output,"[",1) &&
        (!builtin || (broot && scan_root(&r,broot,"builtin",e))) &&
        (!user || scan_root(&r,uroot,"user",e)) && append(&r.output,"]",1);
    if (okay) *response=r.output.data; else free(r.output.data);
    for (size_t i=0;i<r.seen_count;i++) free(r.seen[i].s);
    free(r.seen);free(broot);if (r.casemap) ucasemap_close(r.casemap);
    return okay?200:503;
}
