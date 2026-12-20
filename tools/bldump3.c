/* Read-only JVMTI agent, v3: recover PLAINTEXT from the live parsed klass via
 * GetConstantPool / GetBytecodes / GetClassMethods / GetClassFields. These read
 * the in-memory InstanceKlass (decrypted), not HotSpot's cached (encrypted)
 * class file, so they return plaintext. One self-describing .dump per class.
 * Queries only; never modifies, retransforms, or redefines anything. */
#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <process.h>

static char       g_dir[MAX_PATH] = {0};
static JavaVM    *g_vm    = NULL;
static jvmtiEnv  *g_jvmti = NULL;
static volatile long g_done_count = 0;

/* done-set of class signatures already dumped */
static char **g_done = NULL;
static int    g_done_n = 0, g_done_cap = 0;
static int is_done(const char *s){int i;for(i=0;i<g_done_n;i++)if(strcmp(g_done[i],s)==0)return 1;return 0;}
static void mark_done(const char *s){
    if(g_done_n==g_done_cap){g_done_cap=g_done_cap?g_done_cap*2:4096;g_done=(char**)realloc(g_done,sizeof(char*)*g_done_cap);}
    g_done[g_done_n++]=_strdup(s);
}

static void logline(const char *fmt, long n) {
    char path[MAX_PATH]; snprintf(path, sizeof(path), "%s\\_agent.log", g_dir);
    FILE *f = fopen(path, "a"); if (f) { fprintf(f, fmt, n); fclose(f); }
}

static void w2(FILE*f,unsigned v){fputc((v>>8)&0xff,f);fputc(v&0xff,f);}
static void w4(FILE*f,unsigned v){fputc((v>>24)&0xff,f);fputc((v>>16)&0xff,f);fputc((v>>8)&0xff,f);fputc(v&0xff,f);}
static void wstr(FILE*f,const char*s){unsigned n=s?(unsigned)strlen(s):0;w2(f,n);if(n)fwrite(s,1,n,f);}

static void dump_class(jvmtiEnv *jvmti, JNIEnv *jni, jclass klass, const char *sig) {
    /* file name from signature  Lnet/badlion/foo/Bar;  ->  net.badlion.foo.Bar.dump
     * The filesystem is case-insensitive, so names differing only in case (aET vs
     * aEt) collide and one is lost. Append '_' after every uppercase letter: the
     * underscore positions encode which letters were uppercase, so every case
     * variant maps to a distinct lowercased filename. Read it back by that name. */
    char mangled[512]; size_t oi=0; const char *p = sig+1;        /* skip leading L */
    for (size_t i=0; p[i] && p[i]!=';' && oi<sizeof(mangled)-2; i++) {
        char c=p[i];
        if(c=='/'||c=='$'){ mangled[oi++]='.'; }
        else { mangled[oi++]=c; if(c>='A'&&c<='Z') mangled[oi++]='_'; }
    }
    mangled[oi]=0;
    char fname[MAX_PATH]; snprintf(fname,sizeof(fname),"%s\\%s.dump",g_dir,mangled);
    FILE *f = fopen(fname,"wb"); if(!f) return;

    fwrite("BLD3",1,4,f);
    wstr(f, mangled);

    /* access flags */
    jint mods=0; (*jvmti)->GetClassModifiers(jvmti, klass, &mods); w2(f,(unsigned)mods);

    /* superclass + interfaces (names) */
    jclass sup = (*jni)->GetSuperclass(jni, klass);
    char *ssig=NULL; if(sup){ (*jvmti)->GetClassSignature(jvmti,sup,&ssig,NULL);}
    wstr(f, ssig?ssig:""); if(ssig)(*jvmti)->Deallocate(jvmti,(unsigned char*)ssig);
    if(sup)(*jni)->DeleteLocalRef(jni,sup);
    jint ic=0; jclass*ifs=NULL; (*jvmti)->GetImplementedInterfaces(jvmti,klass,&ic,&ifs);
    w2(f,(unsigned)ic);
    { jint j; for(j=0;j<ic;j++){char*isig=NULL;(*jvmti)->GetClassSignature(jvmti,ifs[j],&isig,NULL);wstr(f,isig?isig:"");if(isig)(*jvmti)->Deallocate(jvmti,(unsigned char*)isig);(*jni)->DeleteLocalRef(jni,ifs[j]);} }
    if(ifs)(*jvmti)->Deallocate(jvmti,(unsigned char*)ifs);

    /* constant pool (plaintext, classfile wire format) */
    jint cpCount=0, cpBytes=0; unsigned char*cp=NULL;
    if((*jvmti)->GetConstantPool(jvmti,klass,&cpCount,&cpBytes,&cp)==JVMTI_ERROR_NONE && cp){
        w2(f,(unsigned)cpCount); w4(f,(unsigned)cpBytes); fwrite(cp,1,(size_t)cpBytes,f);
        (*jvmti)->Deallocate(jvmti,cp);
    } else { w2(f,0); w4(f,0); }

    /* fields */
    jint fc=0; jfieldID*fids=NULL; (*jvmti)->GetClassFields(jvmti,klass,&fc,&fids);
    w2(f,(unsigned)fc);
    { jint j; for(j=0;j<fc;j++){ char*nm=NULL,*sg=NULL; (*jvmti)->GetFieldName(jvmti,klass,fids[j],&nm,&sg,NULL);
        jint fm=0; (*jvmti)->GetFieldModifiers(jvmti,klass,fids[j],&fm);
        wstr(f,nm?nm:""); wstr(f,sg?sg:""); w2(f,(unsigned)fm);
        if(nm)(*jvmti)->Deallocate(jvmti,(unsigned char*)nm); if(sg)(*jvmti)->Deallocate(jvmti,(unsigned char*)sg); } }
    if(fids)(*jvmti)->Deallocate(jvmti,(unsigned char*)fids);

    /* methods: name, sig, flags, bytecode */
    jint mc=0; jmethodID*mids=NULL; (*jvmti)->GetClassMethods(jvmti,klass,&mc,&mids);
    w2(f,(unsigned)mc);
    { jint j; for(j=0;j<mc;j++){ char*nm=NULL,*sg=NULL; (*jvmti)->GetMethodName(jvmti,mids[j],&nm,&sg,NULL);
        jint mm=0; (*jvmti)->GetMethodModifiers(jvmti,mids[j],&mm);
        wstr(f,nm?nm:""); wstr(f,sg?sg:""); w2(f,(unsigned)mm);
        jint blen=0; unsigned char*bc=NULL;
        if((*jvmti)->GetBytecodes(jvmti,mids[j],&blen,&bc)==JVMTI_ERROR_NONE && bc){
            w4(f,(unsigned)blen); fwrite(bc,1,(size_t)blen,f); (*jvmti)->Deallocate(jvmti,bc);
        } else { w4(f,0xffffffffu); }   /* native/abstract: no code */
        if(nm)(*jvmti)->Deallocate(jvmti,(unsigned char*)nm); if(sg)(*jvmti)->Deallocate(jvmti,(unsigned char*)sg); } }
    if(mids)(*jvmti)->Deallocate(jvmti,(unsigned char*)mids);

    fclose(f);
    InterlockedIncrement(&g_done_count);
}

static void pass(jvmtiEnv *jvmti, JNIEnv *jni) {
    jint n=0; jclass*classes=NULL;
    if((*jvmti)->GetLoadedClasses(jvmti,&n,&classes)!=JVMTI_ERROR_NONE) return;
    jint k, seen=0;
    for(k=0;k<n;k++){
        char*sig=NULL;
        if((*jvmti)->GetClassSignature(jvmti,classes[k],&sig,NULL)==JVMTI_ERROR_NONE && sig){
            if(strncmp(sig,"Lnet/badlion/",13)==0){ seen++; if(!is_done(sig)){ mark_done(sig); dump_class(jvmti,jni,classes[k],sig); } }
            (*jvmti)->Deallocate(jvmti,(unsigned char*)sig);
        }
        (*jni)->DeleteLocalRef(jni,classes[k]);
    }
    (*jvmti)->Deallocate(jvmti,(unsigned char*)classes);
    logline("pass: net/badlion loaded=%ld\n",(long)seen);
    logline("pass done, total dumped=%ld\n",(long)g_done_count);
}

static unsigned __stdcall worker(void *arg){
    (void)arg; JNIEnv*jni=NULL;
    (*g_vm)->AttachCurrentThreadAsDaemon(g_vm,(void**)&jni,NULL);
    int i; for(i=0;i<5;i++){ Sleep(i==0?25000:(i<3?30000:45000)); pass(g_jvmti,jni); }
    (*g_vm)->DetachCurrentThread(g_vm);
    return 0;
}

static void JNICALL OnVMInit(jvmtiEnv*jvmti,JNIEnv*jni,jthread t){(void)jvmti;(void)jni;(void)t;logline("VMInit; starting worker%ld\n",0);_beginthreadex(NULL,0,worker,NULL,0,NULL);}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM*vm,char*options,void*reserved){
    (void)reserved;
    strncpy(g_dir,(options&&options[0])?options:"C:\\badlion-dump",sizeof(g_dir)-1);
    CreateDirectoryA(g_dir,NULL); g_vm=vm;
    logline("agent v3 loaded%ld\n",0);
    if((*vm)->GetEnv(vm,(void**)&g_jvmti,JVMTI_VERSION_1_2)!=JNI_OK||!g_jvmti){logline("GetEnv failed%ld\n",0);return JNI_OK;}
    jvmtiCapabilities caps; memset(&caps,0,sizeof(caps));
    caps.can_get_constant_pool=1; caps.can_get_bytecodes=1; caps.can_get_source_file_name=1;
    if((*g_jvmti)->AddCapabilities(g_jvmti,&caps)!=JVMTI_ERROR_NONE){logline("AddCapabilities failed%ld\n",0);return JNI_OK;}
    jvmtiEventCallbacks cbs; memset(&cbs,0,sizeof(cbs)); cbs.VMInit=&OnVMInit;
    (*g_jvmti)->SetEventCallbacks(g_jvmti,&cbs,sizeof(cbs));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti,JVMTI_ENABLE,JVMTI_EVENT_VM_INIT,NULL);
    logline("init ok%ld\n",0);
    return JNI_OK;
}
JNIEXPORT void JNICALL Agent_OnUnload(JavaVM*vm){(void)vm;}
