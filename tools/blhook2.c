/* JVMTI agent, capture phase 2: redirect several Wrapper native cosmetic methods
 * via NativeMethodBind, call the originals, and log their inputs/outputs so the
 * unlock transform can be written. Returns originals unchanged. Read-only. */
#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static char      g_dir[MAX_PATH] = {0};
static jvmtiEnv *g_jvmti = NULL;

typedef jstring (JNICALL *fn_ss_t)(JNIEnv*, jobject, jstring);  /* (String)String */
typedef jstring (JNICALL *fn_s_t )(JNIEnv*, jobject);           /* ()String */

static fn_ss_t o_getAvail=NULL, o_checkBulk=NULL, o_enable=NULL;
static fn_s_t  o_getStore=NULL;
static volatile long g_n = 0;

static void logmsg(const char*s){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\_hook.log",g_dir);FILE*f=fopen(p,"a");if(f){fprintf(f,"%s\n",s);fclose(f);}}
static void blob(const char*stem,int n,const char*d,size_t len){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\%s_%d.json",g_dir,stem,n);FILE*f=fopen(p,"wb");if(f){if(d&&len)fwrite(d,1,len,f);fclose(f);}}

static void cap(JNIEnv*env, const char*tag, jstring arg, jstring res){
    int n=(int)InterlockedIncrement(&g_n);
    char hdr[256];
    if(arg){const char*a=(*env)->GetStringUTFChars(env,arg,NULL);if(a){blob(tag,n,a,strlen(a));snprintf(hdr,sizeof(hdr),"%s #%d arg_len=%zu",tag,n,strlen(a));logmsg(hdr);(*env)->ReleaseStringUTFChars(env,arg,a);} }
    else { snprintf(hdr,sizeof(hdr),"%s #%d arg=none",tag,n); logmsg(hdr); }
    if(res){const char*r=(*env)->GetStringUTFChars(env,res,NULL);if(r){char nm[64];snprintf(nm,sizeof(nm),"%s_ret",tag);blob(nm,n,r,strlen(r));snprintf(hdr,sizeof(hdr),"%s #%d ret_len=%zu",tag,n,strlen(r));logmsg(hdr);(*env)->ReleaseStringUTFChars(env,res,r);} }
    else { snprintf(hdr,sizeof(hdr),"%s #%d ret=null",tag,n); logmsg(hdr); }
}

static jstring JNICALL h_getAvail (JNIEnv*e,jobject s,jstring a){jstring r=o_getAvail?o_getAvail(e,s,a):NULL; cap(e,"avail",a,r); return r;}
static jstring JNICALL h_checkBulk(JNIEnv*e,jobject s,jstring a){jstring r=o_checkBulk?o_checkBulk(e,s,a):NULL; cap(e,"bulk",a,r); return r;}
static jstring JNICALL h_enable   (JNIEnv*e,jobject s,jstring a){jstring r=o_enable?o_enable(e,s,a):NULL; cap(e,"enable",a,r); return r;}
static jstring JNICALL h_getStore (JNIEnv*e,jobject s){jstring r=o_getStore?o_getStore(e,s):NULL; cap(e,"store",NULL,r); return r;}

static void JNICALL OnBind(jvmtiEnv*jvmti,JNIEnv*jni,jthread t,jmethodID m,void*addr,void**newp){
    (void)jni;(void)t; char*nm=NULL,*sg=NULL;
    if((*jvmti)->GetMethodName(jvmti,m,&nm,&sg,NULL)==JVMTI_ERROR_NONE && nm){
        char b[256];
        if(!strcmp(nm,"getAvailableCosmetics")){o_getAvail=(fn_ss_t)addr;*newp=(void*)&h_getAvail;snprintf(b,sizeof(b),"hook %s",nm);logmsg(b);}
        else if(!strcmp(nm,"checkCosmeticsBulk")){o_checkBulk=(fn_ss_t)addr;*newp=(void*)&h_checkBulk;snprintf(b,sizeof(b),"hook %s",nm);logmsg(b);}
        else if(!strcmp(nm,"enableCosmetic")){o_enable=(fn_ss_t)addr;*newp=(void*)&h_enable;snprintf(b,sizeof(b),"hook %s",nm);logmsg(b);}
        else if(!strcmp(nm,"getStoreItems")){o_getStore=(fn_s_t)addr;*newp=(void*)&h_getStore;snprintf(b,sizeof(b),"hook %s",nm);logmsg(b);}
    }
    if(nm)(*jvmti)->Deallocate(jvmti,(unsigned char*)nm);
    if(sg)(*jvmti)->Deallocate(jvmti,(unsigned char*)sg);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM*vm,char*options,void*reserved){
    (void)reserved; strncpy(g_dir,(options&&options[0])?options:"C:\\badlion-dump",sizeof(g_dir)-1); CreateDirectoryA(g_dir,NULL);
    logmsg("capture2 loaded");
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
