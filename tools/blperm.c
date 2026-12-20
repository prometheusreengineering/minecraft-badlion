/* Capture agent: log getWebPermissions() and Unlock() returns to learn the
 * premium permission format. Read-only (passes originals through). */
#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static char g_dir[MAX_PATH]={0};
static jvmtiEnv *g_jvmti=NULL;
typedef jstring (JNICALL *fn_s_t)(JNIEnv*,jobject);
static fn_s_t o_webperm=NULL;
static volatile long g_n=0;

static void logmsg(const char*s){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\_perm.log",g_dir);FILE*f=fopen(p,"a");if(f){fprintf(f,"%s\n",s);fclose(f);}}
static void blob(const char*tag,int n,const char*d){char p[MAX_PATH];snprintf(p,sizeof(p),"%s\\%s_%d.json",g_dir,tag,n);FILE*f=fopen(p,"wb");if(f){if(d)fputs(d,f);fclose(f);}}

static jstring JNICALL h_webperm(JNIEnv*e,jobject s){
    jstring r=o_webperm?o_webperm(e,s):NULL; int n=(int)InterlockedIncrement(&g_n);
    if(r){const char*c=(*e)->GetStringUTFChars(e,r,NULL);if(c){blob("webperm",n,c);char h[128];snprintf(h,sizeof(h),"getWebPermissions #%d len=%zu",n,strlen(c));logmsg(h);(*e)->ReleaseStringUTFChars(e,r,c);}}
    else logmsg("getWebPermissions -> null");
    return r;
}

static void JNICALL OnBind(jvmtiEnv*j,JNIEnv*ji,jthread t,jmethodID m,void*addr,void**np){
    (void)ji;(void)t;char*nm=NULL,*sg=NULL;
    if((*j)->GetMethodName(j,m,&nm,&sg,NULL)==JVMTI_ERROR_NONE&&nm){
        if(!strcmp(nm,"getWebPermissions")){o_webperm=(fn_s_t)addr;*np=(void*)&h_webperm;logmsg("hooked getWebPermissions");}
    }
    if(nm)(*j)->Deallocate(j,(unsigned char*)nm); if(sg)(*j)->Deallocate(j,(unsigned char*)sg);
}
JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM*vm,char*o,void*r){(void)r;strncpy(g_dir,(o&&o[0])?o:"C:\\badlion-probe",sizeof(g_dir)-1);CreateDirectoryA(g_dir,NULL);logmsg("perm capture loaded");
    if((*vm)->GetEnv(vm,(void**)&g_jvmti,JVMTI_VERSION_1_2)!=JNI_OK)return JNI_OK;
    jvmtiCapabilities c;memset(&c,0,sizeof(c));c.can_generate_native_method_bind_events=1;(*g_jvmti)->AddCapabilities(g_jvmti,&c);
    jvmtiEventCallbacks cb;memset(&cb,0,sizeof(cb));cb.NativeMethodBind=&OnBind;(*g_jvmti)->SetEventCallbacks(g_jvmti,&cb,sizeof(cb));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti,JVMTI_ENABLE,JVMTI_EVENT_NATIVE_METHOD_BIND,NULL);logmsg("armed");return JNI_OK;}
JNIEXPORT void JNICALL Agent_OnUnload(JavaVM*vm){(void)vm;}
