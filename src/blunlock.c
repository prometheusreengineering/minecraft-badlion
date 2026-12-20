/* JVMTI agent: unlock all Badlion cosmetics AND persist equipped ones.
 *
 * getAvailableCosmetics is replaced with a merge of the full catalog
 * (getStoreItems, all items -> all owned) and the user's real owned list
 * (deduped), with "active":true injected for the cosmeticIds we have saved as
 * equipped. enable/disable calls are recorded to equipped.txt and forced to
 * succeed. All changes are local to this JVM. */
#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <process.h>

static char      g_dir[MAX_PATH] = {0};
static jvmtiEnv *g_jvmti = NULL;

typedef jstring (JNICALL *fn_ss_t)(JNIEnv*, jobject, jstring);
typedef jstring (JNICALL *fn_s_t )(JNIEnv*, jobject);
static fn_ss_t o_getAvail=NULL, o_enable=NULL, o_disable=NULL, o_enableBulk=NULL, o_disableBulk=NULL, o_update=NULL;
static fn_s_t  o_getStore=NULL, o_webperm=NULL;
static volatile long g_upd=0;

static CRITICAL_SECTION g_lock;
static char *g_catalog = NULL;            /* live store catalog JSON (getStoreItems / file) */
static char *g_real    = NULL;            /* real owned list JSON (getAvailableCosmetics) */
static char *g_full    = NULL;            /* full local render catalog, API-shaped (fullcatalog.json) */
static char *g_fullstore = NULL;          /* full local catalog, store-shaped (fullstore.json) */
typedef struct { int id; char type[32]; } equip_t;
typedef struct { int id; char type[40]; } emit_t;   /* (id,type) already emitted, for dedup */
static equip_t *g_equip = NULL; static int g_equip_n=0, g_equip_cap=0;

/* saved cosmetic settings (full updateCosmetic args), to replay after login */
static char **g_set = NULL; static int g_set_n=0, g_set_cap=0;

static void logmsg(const char*s){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\_unlock.log",g_dir);FILE*f=fopen(p,"a");if(f){fprintf(f,"%s\n",s);fclose(f);}}
/* diagnostic: log a hook's raw argument (args are small JSON), so unexpected
 * payload shapes (e.g. a disable with no cosmeticId, or a colour write) surface. */
static void logarg(const char*tag,const char*arg){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\_unlock.log",g_dir);FILE*f=fopen(p,"a");if(f){fprintf(f,"%s ARG: %.900s\n",tag,arg?arg:"(null)");fclose(f);}}

static int catalog_type_of(int id,char*out,size_t osz);   /* fwd decl */

/* ---------------- equipped-set persistence, keyed by (id,type), one per type ---------------- */
/* an item is equipped if its (id,type) matches; a stored empty type matches any (bulk) */
static int equip_has(int id,const char*type){int i;for(i=0;i<g_equip_n;i++){ if(g_equip[i].id!=id) continue; if(!type||!type[0]||!g_equip[i].type[0]||!strcmp(g_equip[i].type,type)) return 1; } return 0;}
static void equip_save_locked(void){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\equipped.txt",g_dir);FILE*f=fopen(p,"w");if(f){int i;for(i=0;i<g_equip_n;i++)fprintf(f,"%d %s\n",g_equip[i].id,g_equip[i].type);fclose(f);}}
static void equip_push_locked(int id,const char*type){ if(g_equip_n==g_equip_cap){g_equip_cap=g_equip_cap?g_equip_cap*2:16;g_equip=(equip_t*)realloc(g_equip,sizeof(equip_t)*g_equip_cap);} g_equip[g_equip_n].id=id; strncpy(g_equip[g_equip_n].type,type?type:"",31); g_equip[g_equip_n].type[31]=0; g_equip_n++; }
static void equip_add(int id,const char*type){ EnterCriticalSection(&g_lock);
    if(id>=0){ if(type&&type[0]){ int i; for(i=0;i<g_equip_n;){ if(!strcmp(g_equip[i].type,type)) g_equip[i]=g_equip[--g_equip_n]; else i++; } }  /* one per type */
        int ex=0,i; for(i=0;i<g_equip_n;i++) if(g_equip[i].id==id && !strcmp(g_equip[i].type,type?type:"")){ex=1;break;} if(!ex) equip_push_locked(id,type); equip_save_locked(); }
    LeaveCriticalSection(&g_lock); }
static void equip_remove(int id,const char*type){ EnterCriticalSection(&g_lock); int i; for(i=0;i<g_equip_n;){ if(g_equip[i].id==id && (!type||!type[0]||!strcmp(g_equip[i].type,type))) g_equip[i]=g_equip[--g_equip_n]; else i++; } equip_save_locked(); LeaveCriticalSection(&g_lock); }
/* remove every equipped entry of a type (the client disables a slot type-level:
 * disableCosmetic sends {"cosmeticType":"MASK"} with no id). */
static void equip_remove_type(const char*type){ if(!type||!type[0])return; EnterCriticalSection(&g_lock); int i; for(i=0;i<g_equip_n;){ if(!strcmp(g_equip[i].type,type)) g_equip[i]=g_equip[--g_equip_n]; else i++; } equip_save_locked(); LeaveCriticalSection(&g_lock); }
static void equip_load(void){
    char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\equipped.txt",g_dir);FILE*f=fopen(p,"r");if(!f)return;
    char line[128]; while(fgets(line,sizeof(line),f)){ int id; char tp[32]={0}; int got=sscanf(line,"%d %31s",&id,tp); if(got>=1){ if(got<2){ catalog_type_of(id,tp,sizeof(tp)); }  /* migrate old id-only format */
        /* dedupe by type on load */ if(tp[0]){ int i; for(i=0;i<g_equip_n;){ if(!strcmp(g_equip[i].type,tp)) g_equip[i]=g_equip[--g_equip_n]; else i++; } }
        equip_push_locked(id,tp); } }
    fclose(f);
}

/* ---------------- cosmetic-settings persistence (updateCosmetic args) ---------------- */
/* key = "id_<N>__<TYPE>" when cosmetic>=0, else "type_<TYPE>" (cosmetic:-1, the
 * open editor). The type MUST be part of the id key: cosmeticIds repeat across
 * types (id 1 is both INSIDER_NAMETAG_ICON and INSIDER_NAMETAG_BORDER), so an
 * id-only key let one type's settings overwrite another's. */
static void settings_key(const char*arg,char*out,size_t osz){
    out[0]=0; const char*c=strstr(arg,"\"cosmetic\""); int id=-99;
    if(c){ c+=10; while(*c&&(*c==':'||*c==' '))c++; id=atoi(c); }
    char tp[64]={0}; const char*t=strstr(arg,"\"type\""); if(t){ t=strchr(t,':'); if(t){ t++; while(*t&&(*t==' '||*t=='"'))t++; size_t i=0; while(*t&&*t!='"'&&i<sizeof(tp)-1)tp[i++]=*t++; tp[i]=0; } }
    if(id>=0){ snprintf(out,osz,"id_%d__%s",id,tp[0]?tp:"X"); return; }
    if(tp[0]){ snprintf(out,osz,"type_%s",tp); return; }
    snprintf(out,osz,"unknown");
}
static void set_mem_put(const char*arg){      /* replace by key, else add (caller holds lock) */
    char k[96]; settings_key(arg,k,sizeof(k)); int i;
    for(i=0;i<g_set_n;i++){ char ek[96]; settings_key(g_set[i],ek,sizeof(ek)); if(!strcmp(ek,k)){ free(g_set[i]); g_set[i]=_strdup(arg); return; } }
    if(g_set_n==g_set_cap){g_set_cap=g_set_cap?g_set_cap*2:16;g_set=(char**)realloc(g_set,sizeof(char*)*g_set_cap);} g_set[g_set_n++]=_strdup(arg);
}
static void settings_save(const char*arg){
    char k[96]; settings_key(arg,k,sizeof(k));
    char dir[MAX_PATH]; snprintf(dir,sizeof(dir),"%s\\settings",g_dir); CreateDirectoryA(dir,NULL);
    char p[MAX_PATH]; snprintf(p,sizeof(p),"%s\\%s.json",dir,k); FILE*f=fopen(p,"wb"); if(f){fputs(arg,f);fclose(f);}
    /* drop the legacy id-only file (pre type-keying), so an old collision clears */
    { const char*c=strstr(arg,"\"cosmetic\""); if(c){ c+=10; while(*c==':'||*c==' ')c++; int id=atoi(c); if(id>=0){ char lp[MAX_PATH]; snprintf(lp,sizeof(lp),"%s\\id_%d.json",dir,id); remove(lp); } } }
    EnterCriticalSection(&g_lock); set_mem_put(arg); LeaveCriticalSection(&g_lock);
}
static void settings_load(void){
    char pat[MAX_PATH]; snprintf(pat,sizeof(pat),"%s\\settings\\*.json",g_dir);
    WIN32_FIND_DATAA fd; HANDLE h=FindFirstFileA(pat,&fd);
    if(h==INVALID_HANDLE_VALUE) return;
    do{ char p[MAX_PATH]; snprintf(p,sizeof(p),"%s\\settings\\%s",g_dir,fd.cFileName);
        FILE*f=fopen(p,"rb"); if(f){ fseek(f,0,SEEK_END); long n=ftell(f); fseek(f,0,SEEK_SET); if(n>0&&n<1024*1024){ char*b=malloc((size_t)n+1); if(b){ size_t g=fread(b,1,(size_t)n,f); b[g]=0; EnterCriticalSection(&g_lock); set_mem_put(b); LeaveCriticalSection(&g_lock); free(b);} } fclose(f);} }
    while(FindNextFileA(h,&fd));
    FindClose(h);
}

/* ---------------- catalog / real caching ---------------- */
static int looks_ok(const char *s){ return s && strstr(s,"\"cosmetics\"") && !strstr(s,"\"error\""); }
static void load_catalog_file(void){char path[MAX_PATH];snprintf(path,sizeof(path),"%s\\catalog.json",g_dir);FILE*f=fopen(path,"rb");if(!f)return;fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);if(n>0&&n<16*1024*1024){char*b=malloc((size_t)n+1);if(b){size_t g=fread(b,1,(size_t)n,f);b[g]=0;EnterCriticalSection(&g_lock);free(g_catalog);g_catalog=b;LeaveCriticalSection(&g_lock);}}fclose(f);}
/* full local render catalog, built offline from the game's own blc/cosmetics/cosmetics.json
 * (all items the client has models/textures for, not just the purchasable API subset). */
static void load_full_file(void){char path[MAX_PATH];snprintf(path,sizeof(path),"%s\\fullcatalog.json",g_dir);FILE*f=fopen(path,"rb");if(!f)return;fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);if(n>0&&n<32*1024*1024){char*b=malloc((size_t)n+1);if(b){size_t g=fread(b,1,(size_t)n,f);b[g]=0;EnterCriticalSection(&g_lock);free(g_full);g_full=b;LeaveCriticalSection(&g_lock);}}fclose(f);}
static void load_fullstore_file(void){char path[MAX_PATH];snprintf(path,sizeof(path),"%s\\fullstore.json",g_dir);FILE*f=fopen(path,"rb");if(!f)return;fseek(f,0,SEEK_END);long n=ftell(f);fseek(f,0,SEEK_SET);if(n>0&&n<32*1024*1024){char*b=malloc((size_t)n+1);if(b){size_t g=fread(b,1,(size_t)n,f);b[g]=0;EnterCriticalSection(&g_lock);free(g_fullstore);g_fullstore=b;LeaveCriticalSection(&g_lock);}}fclose(f);}
static void cache_catalog(const char*s){if(!looks_ok(s))return;EnterCriticalSection(&g_lock);char*c=_strdup(s);if(c){free(g_catalog);g_catalog=c;}LeaveCriticalSection(&g_lock);}
static void cache_real(const char*s){if(!looks_ok(s))return;EnterCriticalSection(&g_lock);char*c=_strdup(s);if(c){free(g_real);g_real=c;}LeaveCriticalSection(&g_lock);
    /* also dump the raw real owned list, to inspect how configured items come back */
    char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\real_latest.json",g_dir);FILE*f=fopen(p,"wb");if(f){fputs(s,f);fclose(f);} }

/* ---------------- JSON helpers (string/depth aware) ---------------- */
/* content bounds of the "cosmetics":[ ... ] array within s */
static int find_cosmetics_array(const char*s, size_t*cstart, size_t*cend){
    const char*k=strstr(s,"\"cosmetics\""); if(!k)return 0;
    const char*b=strchr(k,'['); if(!b)return 0;
    size_t i=(size_t)(b-s); int depth=0,instr=0,esc=0;
    for(; s[i]; i++){ char c=s[i];
        if(instr){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')instr=0; }
        else { if(c=='"')instr=1; else if(c=='[')depth++; else if(c==']'){ depth--; if(depth==0){ *cstart=(size_t)(b-s)+1; *cend=i; return 1; } } }
    }
    return 0;
}
/* next top-level {object} in arr[*pos..len). advances *pos past it. */
static int next_object(const char*arr,size_t len,size_t*pos,size_t*ostart,size_t*oend){
    size_t i=*pos; while(i<len && arr[i]!='{') i++; if(i>=len)return 0;
    size_t start=i; int depth=0,instr=0,esc=0;
    for(; i<len; i++){ char c=arr[i];
        if(instr){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')instr=0; }
        else { if(c=='"')instr=1; else if(c=='{')depth++; else if(c=='}'){ depth--; if(depth==0){ i++; break; } } }
    }
    *ostart=start; *oend=i; *pos=i; return 1;
}
static int obj_id(const char*arr,size_t ostart,size_t oend){
    const char*k="\"cosmeticId\""; size_t kl=strlen(k);
    size_t i=ostart; for(; i+kl<=oend; i++){ if(memcmp(arr+i,k,kl)==0){ i+=kl; while(i<oend && (arr[i]==':'||arr[i]==' '||arr[i]=='"'))i++; return atoi(arr+i);} }
    return -1;
}
static void obj_type(const char*arr,size_t ostart,size_t oend,char*out,size_t osz){
    out[0]=0; const char*k="\"cosmeticType\":\""; size_t kl=strlen(k);
    size_t i=ostart; for(; i+kl<=oend; i++){ if(memcmp(arr+i,k,kl)==0){ i+=kl; size_t j=0; while(i<oend&&arr[i]!='"'&&j<osz-1)out[j++]=arr[i++]; out[j]=0; return; } }
}
/* extract the "{...}" value of "extra_data" from a saved updateCosmetic arg */
static char* extract_extra(const char*arg){
    const char*k=strstr(arg,"\"extra_data\":"); if(!k)return NULL; const char*v=k+13; while(*v==' ')v++;
    if(*v!='{') return NULL;
    int d=0,instr=0,esc=0; const char*p=v;
    for(; *p; p++){ char c=*p; if(instr){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')instr=0; } else { if(c=='"')instr=1; else if(c=='{')d++; else if(c=='}'){ d--; if(d==0){ p++; break; } } } }
    size_t len=(size_t)(p-v); char*out=malloc(len+1); memcpy(out,v,len); out[len]=0; return out;
}
/* find the saved extra_data for an item (caller holds lock). The same equipped
 * cosmetic is written under two keys: id_<N> (the colour picker sends a concrete
 * id) and type_<TYPE> (the settings dialog sends cosmetic:-1 = "the open one").
 * Merge both so every field (colour, location, ...) is restored, with the
 * id-keyed values taking precedence on a conflict. */
static char* setting_extra_for(int id,const char*type){
    char idk[96],tpk[96]; snprintf(idk,sizeof(idk),"id_%d__%s",id,type?type:""); snprintf(tpk,sizeof(tpk),"type_%s",type?type:"");
    int i; char*idm=NULL,*tpm=NULL;
    for(i=0;i<g_set_n;i++){ char k[96]; settings_key(g_set[i],k,sizeof(k)); if(!strcmp(k,idk))idm=g_set[i]; else if(!strcmp(k,tpk))tpm=g_set[i]; }
    char*ia=idm?extract_extra(idm):NULL;   /* high precedence (last) */
    char*ta=tpm?extract_extra(tpm):NULL;   /* low precedence (first) */
    if(!ia && !ta) return NULL;
    const char*A=ta?ta:"", *B=ia?ia:"";
    size_t la=strlen(A), lb=strlen(B);
    const char*ai=(la>=2)?A+1:""; size_t ail=(la>=2)?la-2:0;   /* inner, braces stripped */
    const char*bi=(lb>=2)?B+1:""; size_t bil=(lb>=2)?lb-2:0;
    char*m=(char*)malloc(ail+bil+8); size_t oi=0; m[oi++]='{';
    if(ail){ memcpy(m+oi,ai,ail); oi+=ail; }
    if(ail&&bil) m[oi++]=',';
    if(bil){ memcpy(m+oi,bi,bil); oi+=bil; }
    m[oi++]='}'; m[oi]=0;
    free(ia); free(ta); return m;
}

/* write object [ostart,oend) to out at oi. Strips ,?"active":bool and prepends
 * "active":true, when 'equip'. When gdata!=NULL, strips any existing
 * ,?"globalData":{..} and prepends "globalData":<gdata>,. returns new oi. */
static size_t put_object(char*out,size_t oi,const char*arr,size_t ostart,size_t oend,int equip,const char*gdata){
    const char*ginner=NULL; size_t ginnl=0;
    if(gdata){ size_t gl=strlen(gdata); if(gl>=2){ ginner=gdata+1; ginnl=gl-2; } }   /* extra_data without braces */
    out[oi++]='{';
    if(equip){ const char*a="\"active\":true,"; size_t al=strlen(a); memcpy(out+oi,a,al); oi+=al; }
    if(gdata){ oi += (size_t)sprintf(out+oi,"\"globalData\":%s,",gdata); }
    size_t i=ostart+1;
    while(i<oend){
        /* merge extra_data fields into cosmeticData so cosmeticData-read settings (e.g. petData) apply */
        if(gdata && i+15<=oend && memcmp(arr+i,"\"cosmeticData\":",15)==0){
            memcpy(out+oi,"\"cosmeticData\":",15); oi+=15; i+=15;
            if(i<oend && arr[i]=='{'){ out[oi++]='{'; i++;
                if(ginnl){ memcpy(out+oi,ginner,ginnl); oi+=ginnl; size_t k=i; while(k<oend&&arr[k]==' ')k++; if(k<oend&&arr[k]!='}') out[oi++]=','; }
            }
            continue;
        }
        if(arr[i]=='"' && i+9<=oend && memcmp(arr+i,"\"active\":",9)==0){
            size_t j=i+9;
            if(j+4<=oend && memcmp(arr+j,"true",4)==0) j+=4;
            else if(j+5<=oend && memcmp(arr+j,"false",5)==0) j+=5;
            else { out[oi++]=arr[i++]; continue; }
            if(j<oend && arr[j]==',') j++; else if(oi>0 && out[oi-1]==',') oi--;
            i=j; continue;
        }
        if(gdata && arr[i]=='"' && i+13<=oend && memcmp(arr+i,"\"globalData\":",13)==0){
            size_t j=i+13;
            if(j<oend && arr[j]=='{'){ int d=0,instr=0,esc=0; for(; j<oend; j++){ char c=arr[j]; if(instr){ if(esc)esc=0; else if(c=='\\')esc=1; else if(c=='"')instr=0; } else { if(c=='"')instr=1; else if(c=='{')d++; else if(c=='}'){ d--; if(d==0){ j++; break; } } } } }
            else { while(j<oend && arr[j]!=',' && arr[j]!='}') j++; }
            if(j<oend && arr[j]==',') j++; else if(oi>0 && out[oi-1]==',') oi--;
            i=j; continue;
        }
        out[oi++]=arr[i++];
    }
    return oi;
}

/* build the merged getAvailableCosmetics response. caller holds g_lock. */
/* emit [ostart,oend) from src with the usual equip/one-active-per-type/settings
 * logic, and record its (id,type). helper for the three JSON-array passes. */
static size_t emit_from(char*out,size_t oi,const char*src,size_t os,size_t oe,
                        int*first,char activated[][32],int*nact,
                        emit_t**emit,int*emn,int*emcap){
    int id=obj_id(src,os,oe); char tp[64]; obj_type(src,os,oe,tp,sizeof(tp));
    int act=0; char*gd=NULL;
    if(equip_has(id,tp)){ gd=setting_extra_for(id,tp);
        int seen=0,t; for(t=0;t<*nact;t++) if(!strcmp(activated[t],tp)){seen=1;break;}
        if(!seen){ act=1; if(tp[0]&&*nact<128){ strncpy(activated[*nact],tp,31); activated[*nact][31]=0; (*nact)++; } } }
    if(!*first) out[oi++]=','; *first=0;
    oi=put_object(out,oi,src,os,oe,act,gd); free(gd);
    if(*emn==*emcap){ *emcap=*emcap?*emcap*2:1024; *emit=(emit_t*)realloc(*emit,sizeof(emit_t)*(size_t)*emcap); }
    (*emit)[*emn].id=id; strncpy((*emit)[*emn].type,tp,39); (*emit)[*emn].type[39]=0; (*emn)++;
    return oi;
}
static int emit_has(emit_t*emit,int emn,int id,const char*tp){ int i; for(i=0;i<emn;i++) if(emit[i].id==id && !strcmp(emit[i].type,tp)) return 1; return 0; }

static char* build_merged_locked(void){
    if(!g_catalog && !g_full) return NULL;
    size_t cl=g_catalog?strlen(g_catalog):0, rl=g_real?strlen(g_real):0, fl=g_full?strlen(g_full):0;
    char*out=(char*)malloc(cl+rl+fl+(size_t)g_equip_n*800+(size_t)g_set_n*1400+4096); if(!out)return NULL;
    size_t oi=0; const char*HDR="{\"cosmetics\":["; memcpy(out,HDR,strlen(HDR)); oi=strlen(HDR);
    int first=1;
    int *catids=NULL,catn=0,catcap=0;
    char activated[128][32]; int nact=0;      /* types already given an active item */
    emit_t *emit=NULL; int emn=0,emcap=0;      /* (id,type) emitted so far, for full-catalog dedup */
    size_t cs,ce;
    /* 1. live store catalog */
    if(g_catalog && find_cosmetics_array(g_catalog,&cs,&ce)){
        size_t pos=cs,os,oe;
        while(next_object(g_catalog,ce,&pos,&os,&oe)){
            int id=obj_id(g_catalog,os,oe);
            if(catn==catcap){catcap=catcap?catcap*2:512;catids=(int*)realloc(catids,sizeof(int)*catcap);} catids[catn++]=id;
            oi=emit_from(out,oi,g_catalog,os,oe,&first,activated,&nact,&emit,&emn,&emcap);
        }
    }
    /* 2. genuinely-owned items not in the store (dedup by id, as before) */
    if(g_real && find_cosmetics_array(g_real,&cs,&ce)){
        size_t pos=cs,os,oe;
        while(next_object(g_real,ce,&pos,&os,&oe)){
            int id=obj_id(g_real,os,oe);
            int dup=0,i; for(i=0;i<catn;i++) if(catids[i]==id){dup=1;break;}
            if(dup) continue;
            oi=emit_from(out,oi,g_real,os,oe,&first,activated,&nact,&emit,&emn,&emcap);
        }
    }
    free(catids);
    /* 3. synthetic INSIDER_* items (nametag border/message/icon). Premium+ features
     * the server never lists, rendered from saved updateCosmetic settings:
     * type + extra_data -> globalData, active:true. Emitted before the full-catalog
     * pass so the full catalog's non-active placeholder (same id,type) is skipped. */
    {
        int si;
        for(si=0; si<g_set_n; si++){
            const char*arg=g_set[si]; if(!arg) continue;
            char tp[64]={0}; const char*t=strstr(arg,"\"type\"");
            if(t){ t=strchr(t,':'); if(t){ t++; while(*t==' '||*t=='"')t++; size_t j=0; while(*t&&*t!='"'&&j<sizeof(tp)-1)tp[j++]=*t++; tp[j]=0; } }
            if(strncmp(tp,"INSIDER_",8)!=0) continue;
            int id=-1; const char*c=strstr(arg,"\"cosmetic\""); if(c){ c+=10; while(*c==':'||*c==' ')c++; id=atoi(c); }
            char*extra=extract_extra(arg); if(!extra) continue;
            if(!first) out[oi++]=','; first=0;
            oi += (size_t)sprintf(out+oi,
                "{\"cosmeticId\":%d,\"cosmeticType\":\"%s\",\"cosmeticData\":{},\"active\":true,\"globalData\":%s,\"sourceData\":{\"source\":\"BLD3\"}}",
                id, tp, extra);
            free(extra);
            if(emn==emcap){emcap=emcap?emcap*2:1024;emit=(emit_t*)realloc(emit,sizeof(emit_t)*(size_t)emcap);} emit[emn].id=id; strncpy(emit[emn].type,tp,39); emit[emn].type[39]=0; emn++;
        }
    }
    /* 4. full local render catalog: every item the client can draw but the server
     * never sent (premium cloaks, glowing eyes, all nametag icons, ...), deduped by
     * (id,type) against everything above. Equip/settings handled as usual, so these
     * become equippable and persist. Local only; visible to this player. */
    if(g_full && find_cosmetics_array(g_full,&cs,&ce)){
        size_t pos=cs,os,oe;
        while(next_object(g_full,ce,&pos,&os,&oe)){
            int id=obj_id(g_full,os,oe); char tp[64]; obj_type(g_full,os,oe,tp,sizeof(tp));
            if(emit_has(emit,emn,id,tp)) continue;
            oi=emit_from(out,oi,g_full,os,oe,&first,activated,&nact,&emit,&emn,&emcap);
        }
    }
    free(emit);
    out[oi++]=']'; out[oi++]='}'; out[oi]=0;
    return out;
}

/* ---------------- arg parsing ---------------- */
static int parse_first_id(const char*s){ if(!s)return -1; const char*p=strstr(s,"\"cosmeticId\""); if(!p)return -1; p+=12; while(*p&&(*p==':'||*p==' '||*p=='"'))p++; return atoi(p); }

/* ---------------- hooks ---------------- */
/* append the full local store (fullstore.json) to a getStoreItems response,
 * deduped by (id,type). The client only applies a cosmetic's saved settings for
 * items it registered from getStoreItems; registering all of them is what makes
 * colour / nametag / eyes settings persist for the injected catalog, the same
 * way they already do for real store items. latestProductIds is preserved. */
static char* build_store_merged(const char*orig){
    if(!orig||!g_fullstore) return NULL;
    size_t cs,ce; if(!find_cosmetics_array(orig,&cs,&ce)) return NULL;
    size_t ol=strlen(orig), fsl=strlen(g_fullstore);
    char*out=(char*)malloc(ol+fsl+4096); if(!out) return NULL;
    emit_t*have=NULL; int hn=0,hcap=0;
    { size_t pos=cs,os,oe; while(next_object(orig,ce,&pos,&os,&oe)){ int id=obj_id(orig,os,oe); char tp[64]; obj_type(orig,os,oe,tp,sizeof(tp)); if(hn==hcap){hcap=hcap?hcap*2:512;have=(emit_t*)realloc(have,sizeof(emit_t)*(size_t)hcap);} have[hn].id=id; strncpy(have[hn].type,tp,39); have[hn].type[39]=0; hn++; } }
    size_t oi=ce; memcpy(out,orig,ce);       /* everything up to the array's closing ] */
    int wrote = (hn>0);
    size_t fcs,fce;
    if(find_cosmetics_array(g_fullstore,&fcs,&fce)){
        size_t pos=fcs,os,oe;
        while(next_object(g_fullstore,fce,&pos,&os,&oe)){
            int id=obj_id(g_fullstore,os,oe); char tp[64]; obj_type(g_fullstore,os,oe,tp,sizeof(tp));
            if(emit_has(have,hn,id,tp)) continue;
            if(wrote) out[oi++]=','; wrote=1;
            size_t len=oe-os; memcpy(out+oi,g_fullstore+os,len); oi+=len;
        }
    }
    memcpy(out+oi,orig+ce,ol-ce); oi+=ol-ce; out[oi]=0;   /* "],...latestProductIds...}" */
    free(have);
    return out;
}
static jstring JNICALL h_getStore(JNIEnv*e,jobject s){
    jstring r=o_getStore?o_getStore(e,s):NULL;
    if(r){ const char*c=(*e)->GetStringUTFChars(e,r,NULL);
        if(c){ cache_catalog(c);
            EnterCriticalSection(&g_lock); char*merged=build_store_merged(c); LeaveCriticalSection(&g_lock);
            if(merged){ jstring out=(*e)->NewStringUTF(e,merged); free(merged); (*e)->ReleaseStringUTFChars(e,r,c); logmsg("getStoreItems -> merged full store"); return out; }
            (*e)->ReleaseStringUTFChars(e,r,c);
        }
    }
    return r;
}
/* Directly flip Premium+ on the live Wrapper: set the premium field and add the
 * "insider"/"premiumplus" permissions to the permissions list (what aFY's menu
 * and other gates read via getPermissions().contains(...)). Robust to bF's async
 * permission worker. `w` is the Wrapper instance. */
static void grant_premium(JNIEnv*e,jobject w){
    if(!w) return;
    jclass cls=(*e)->GetObjectClass(e,w); if(!cls) return;
    jfieldID pf=(*e)->GetFieldID(e,cls,"premium","Z"); if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e);
    if(pf)(*e)->SetBooleanField(e,w,pf,JNI_TRUE);
    jfieldID lf=(*e)->GetFieldID(e,cls,"permissions","Ljava/util/List;"); if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e);
    if(!lf){ (*e)->DeleteLocalRef(e,cls); return; }
    jobject list=(*e)->GetObjectField(e,w,lf);
    if(list){
        jclass lc=(*e)->FindClass(e,"java/util/List");
        jmethodID mHas=(*e)->GetMethodID(e,lc,"contains","(Ljava/lang/Object;)Z");
        jmethodID mAdd=(*e)->GetMethodID(e,lc,"add","(Ljava/lang/Object;)Z");
        jmethodID mSize=(*e)->GetMethodID(e,lc,"size","()I");
        const char*perms[2]={"insider","premiumplus"}; int i;
        for(i=0;i<2;i++){ jstring js=(*e)->NewStringUTF(e,perms[i]); if(js){ if(!(*e)->CallBooleanMethod(e,list,mHas,js)) (*e)->CallBooleanMethod(e,list,mAdd,js); if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e); (*e)->DeleteLocalRef(e,js);} }
        jint sz=(*e)->CallIntMethod(e,list,mSize); if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e);
        char b[64]; snprintf(b,sizeof(b),"premium: granted (permissions size=%d)",(int)sz); logmsg(b);
        (*e)->DeleteLocalRef(e,list); (*e)->DeleteLocalRef(e,lc);
    } else logmsg("premium: permissions list is null");
    (*e)->DeleteLocalRef(e,cls);
}
/* getWebPermissions: grant Premium+ by adding the "insider" and "premiumplus"
 * permissions to whatever the server returns, and set the premium field. */
static jstring JNICALL h_webperm(JNIEnv*e,jobject s){
    /* best-effort: flip the Wrapper.premium field so isPremium() is true too */
    jclass cls=(*e)->GetObjectClass(e,s); if(cls){ jfieldID fid=(*e)->GetFieldID(e,cls,"premium","Z"); if((*e)->ExceptionCheck(e))(*e)->ExceptionClear(e); if(fid)(*e)->SetBooleanField(e,s,fid,JNI_TRUE); }
    jstring r=o_webperm?o_webperm(e,s):NULL;
    char*out=NULL; const char*ADD="\"insider\",\"premiumplus\"";
    if(r){ const char*c=(*e)->GetStringUTFChars(e,r,NULL);
        if(c){ if(strstr(c,"\"insider\"")){ out=_strdup(c); }   /* already premium */
            else { const char*nd="\"permissions\":["; const char*p=strstr(c,nd);
                if(p){ size_t pre=(size_t)(p-c)+strlen(nd); int empty=(c[pre]==']');
                    out=(char*)malloc(strlen(c)+48); memcpy(out,c,pre); size_t oi=pre;
                    memcpy(out+oi,ADD,strlen(ADD)); oi+=strlen(ADD); if(!empty)out[oi++]=',';
                    strcpy(out+oi,c+pre); } }
            (*e)->ReleaseStringUTFChars(e,r,c); } }
    if(!out) out=_strdup("{\"permissions\":[\"insider\",\"premiumplus\",\"view\",\"blc4\",\"user\"]}");
    jstring js=(*e)->NewStringUTF(e,out); free(out); logmsg("getWebPermissions -> premium+"); return js;
}
static jstring JNICALL h_getAvail(JNIEnv*e,jobject self,jstring a){
    grant_premium(e,self);                /* keep Premium+ status flipped */
    /* refresh real owned list (preserves genuinely-owned items) */
    if(o_getAvail){ jstring rv=o_getAvail(e,self,a); if(rv){const char*c=(*e)->GetStringUTFChars(e,rv,NULL);if(c){cache_real(c);(*e)->ReleaseStringUTFChars(e,rv,c);}} }
    /* ensure catalog present */
    EnterCriticalSection(&g_lock); int have=g_catalog!=NULL; LeaveCriticalSection(&g_lock);
    if(!have && o_getStore){ jstring st=o_getStore(e,self); if(st){const char*c=(*e)->GetStringUTFChars(e,st,NULL);if(c){cache_catalog(c);(*e)->ReleaseStringUTFChars(e,st,c);}} }
    EnterCriticalSection(&g_lock); char*resp=build_merged_locked(); LeaveCriticalSection(&g_lock);
    if(resp){ jstring out=(*e)->NewStringUTF(e,resp); free(resp); logmsg("getAvailableCosmetics -> merged catalog (+active)"); return out; }
    return o_getAvail?o_getAvail(e,self,a):NULL;
}
/* read the type from either "cosmeticType":"X" (disable) or "type":"X" (enable) */
static void parse_any_type(const char*s,char*out,size_t osz){ out[0]=0; const char*t=strstr(s,"\"cosmeticType\":\""); size_t skip=16; if(!t){t=strstr(s,"\"type\":\""); skip=8;} if(!t)return; t+=skip; size_t i=0; while(*t&&*t!='"'&&i<osz-1)out[i++]=*t++; out[i]=0; }
static jstring JNICALL h_enable(JNIEnv*e,jobject s,jstring a){(void)s;if(a){const char*c=(*e)->GetStringUTFChars(e,a,NULL);if(c){logarg("enableCosmetic",c);char tp[64];parse_any_type(c,tp,sizeof(tp));equip_add(parse_first_id(c),tp);(*e)->ReleaseStringUTFChars(e,a,c);}}logmsg("enableCosmetic -> saved");return (*e)->NewStringUTF(e,"{\"success\":true,\"error\":\"\"}");}
/* disableCosmetic is type-level: {"cosmeticType":"MASK"} with no id. Remove every
 * equipped item of that type (one per type, so that's the active one). If a
 * concrete id is ever present, remove just that (id,type). */
static jstring JNICALL h_disable(JNIEnv*e,jobject s,jstring a){(void)s;
    if(a){const char*c=(*e)->GetStringUTFChars(e,a,NULL);if(c){ logarg("disableCosmetic",c);
        char tp[64]; parse_any_type(c,tp,sizeof(tp)); int id=parse_first_id(c);
        if(id>=0) equip_remove(id,tp[0]?tp:NULL); else if(tp[0]) equip_remove_type(tp);
        (*e)->ReleaseStringUTFChars(e,a,c);} }
    logmsg("disableCosmetic -> saved");return (*e)->NewStringUTF(e,"{\"success\":true,\"error\":\"\"}");}
static void bulk_apply(JNIEnv*e,jstring a,int add){if(!a)return;const char*c=(*e)->GetStringUTFChars(e,a,NULL);if(!c)return;logarg(add?"enableBulk":"disableBulk",c);const char*p=c;while((p=strstr(p,"\"cosmeticId\""))){p+=12;while(*p&&(*p==':'||*p==' '||*p=='"'))p++;int id=atoi(p);if(add)equip_add(id,NULL);else equip_remove(id,NULL);}(*e)->ReleaseStringUTFChars(e,a,c);}
/* updateCosmetic: persist the settings (keyed by (id,type)) and return success
 * locally. We must NOT pass it through: the server rejects premium cosmetic
 * updates (we aren't really premium), which pops "Failed to update..." / the
 * rate-limit warning and makes the client revert the change. Returning success
 * (like enable/disable) lets the client apply it live; our injection into
 * getAvailableCosmetics restores it on relaunch. */
static jstring JNICALL h_update(JNIEnv*e,jobject s,jstring a){
    (void)g_upd;(void)s;
    if(a){const char*c=(*e)->GetStringUTFChars(e,a,NULL);if(c){ logarg("updateCosmetic",c); settings_save(c); logmsg("updateCosmetic -> settings saved (local)"); (*e)->ReleaseStringUTFChars(e,a,c);} }
    return (*e)->NewStringUTF(e,"{\"success\":true,\"error\":\"\"}");
}
/* look up a cosmeticId's type from the catalog/real JSON */
static int catalog_type_of(int id,char*out,size_t osz){
    char needle[32]; snprintf(needle,sizeof(needle),"\"cosmeticId\":%d,",id);
    const char*p = g_catalog?strstr(g_catalog,needle):NULL;
    if(!p && g_real) p=strstr(g_real,needle);
    if(!p) return 0;
    const char*t=strstr(p,"\"cosmeticType\":\""); if(!t)return 0; t+=16;
    size_t i=0; while(*t&&*t!='"'&&i<osz-1)out[i++]=*t++; out[i]=0; return 1;
}
static jstring JNICALL h_enableBulk(JNIEnv*e,jobject s,jstring a){(void)s;bulk_apply(e,a,1);logmsg("enableCosmeticsBulk -> saved");return (*e)->NewStringUTF(e,"{\"success\":true,\"error\":\"\"}");}
static jstring JNICALL h_disableBulk(JNIEnv*e,jobject s,jstring a){(void)s;bulk_apply(e,a,0);logmsg("disableCosmeticBulk -> saved");return (*e)->NewStringUTF(e,"{\"success\":true,\"error\":\"\"}");}

static void JNICALL OnBind(jvmtiEnv*jvmti,JNIEnv*jni,jthread t,jmethodID m,void*addr,void**newp){
    (void)jni;(void)t; char*nm=NULL,*sg=NULL;
    if((*jvmti)->GetMethodName(jvmti,m,&nm,&sg,NULL)==JVMTI_ERROR_NONE && nm){
        int hit=1; char b[160];
        if(!strcmp(nm,"getAvailableCosmetics")){o_getAvail=(fn_ss_t)addr;*newp=(void*)&h_getAvail;}
        else if(!strcmp(nm,"getStoreItems"))     {o_getStore=(fn_s_t)addr;*newp=(void*)&h_getStore;}
        else if(!strcmp(nm,"getWebPermissions")) {o_webperm=(fn_s_t)addr;*newp=(void*)&h_webperm;}
        else if(!strcmp(nm,"enableCosmetic"))     {o_enable=(fn_ss_t)addr;*newp=(void*)&h_enable;}
        else if(!strcmp(nm,"disableCosmetic"))    {o_disable=(fn_ss_t)addr;*newp=(void*)&h_disable;}
        else if(!strcmp(nm,"updateCosmetic"))     {o_update=(fn_ss_t)addr;*newp=(void*)&h_update;}
        else if(!strcmp(nm,"enableCosmeticsBulk")){o_enableBulk=(fn_ss_t)addr;*newp=(void*)&h_enableBulk;}
        else if(!strcmp(nm,"disableCosmeticBulk")){o_disableBulk=(fn_ss_t)addr;*newp=(void*)&h_disableBulk;}
        else hit=0;
        if(hit){snprintf(b,sizeof(b),"hooked %s",nm);logmsg(b);}
    }
    if(nm)(*jvmti)->Deallocate(jvmti,(unsigned char*)nm);
    if(sg)(*jvmti)->Deallocate(jvmti,(unsigned char*)sg);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM*vm,char*options,void*reserved){
    (void)reserved; (void)vm; strncpy(g_dir,(options&&options[0])?options:"C:\\badlion-probe",sizeof(g_dir)-1); CreateDirectoryA(g_dir,NULL);
    InitializeCriticalSection(&g_lock);
    load_catalog_file(); load_full_file(); load_fullstore_file(); equip_load(); settings_load();
    { char b[224]; snprintf(b,sizeof(b),"unlock agent loaded (catalog %s, full-catalog %s, full-store %s, %d equipped, %d settings restored)", g_catalog?"preloaded":"none", g_full?"loaded":"none", g_fullstore?"loaded":"none", g_equip_n, g_set_n); logmsg(b); }
    if((*vm)->GetEnv(vm,(void**)&g_jvmti,JVMTI_VERSION_1_2)!=JNI_OK||!g_jvmti){logmsg("GetEnv failed");return JNI_OK;}
    jvmtiCapabilities c; memset(&c,0,sizeof(c)); c.can_generate_native_method_bind_events=1;
    if((*g_jvmti)->AddCapabilities(g_jvmti,&c)!=JVMTI_ERROR_NONE){logmsg("AddCaps failed");return JNI_OK;}
    jvmtiEventCallbacks cb; memset(&cb,0,sizeof(cb)); cb.NativeMethodBind=&OnBind;
    (*g_jvmti)->SetEventCallbacks(g_jvmti,&cb,sizeof(cb));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti,JVMTI_ENABLE,JVMTI_EVENT_NATIVE_METHOD_BIND,NULL);
    logmsg("armed");
    return JNI_OK;
}
JNIEXPORT void JNICALL Agent_OnUnload(JavaVM*vm){(void)vm;}
