/*
 * bldump3.c  --  recover Badlion's decrypted bytecode (read-only JVMTI agent)
 * ===========================================================================
 *
 * Badlion encrypts its own classes on disk and decrypts them *inside* HotSpot's
 * class parser -- below the JVMTI ClassFileLoadHook -- so a load hook (and a
 * retransform) only ever see ciphertext. This agent instead reads the *live,
 * already-parsed* class from memory with the JVMTI query functions
 * (GetConstantPool / GetBytecodes / GetClassMethods / GetClassFields), which
 * reconstitute from the decrypted InstanceKlass, and so return plaintext.
 *
 * It writes one self-describing `.dump` file per `net.badlion.*` class (format
 * below), read back by tools/parse_dump.py and tools/disasm.py. It only ever
 * queries -- it never redefines, retransforms, or modifies anything.
 *
 * .dump file format (all integers big-endian):
 *   "BLD3"                         magic
 *   u2 len, <bytes>                mangled class name
 *   u2                             access flags
 *   u2 len, <bytes>                superclass signature
 *   u2 count, (u2 len,<bytes>)*    interface signatures
 *   u2 cpCount, u4 cpBytes, <bytes>   constant pool (classfile wire format)
 *   u2 count, (u2,<name> u2,<sig> u2 flags)*   fields
 *   u2 count, (u2,<name> u2,<sig> u2 flags u4 codeLen,<bytecode>)*  methods
 *                                  (codeLen == 0xffffffff means native/abstract)
 */

#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>
#include <process.h>

static char          g_dir[MAX_PATH] = {0};
static JavaVM       *g_vm         = NULL;
static jvmtiEnv     *g_jvmti      = NULL;
static volatile long g_done_count = 0;

/* Set of class signatures already dumped, so each class is written once even
 * though we scan the loaded-class list on every pass. */
static char **g_done = NULL;
static int    g_done_n = 0, g_done_cap = 0;

static int is_done(const char *sig)
{
    int i;
    for (i = 0; i < g_done_n; i++)
        if (strcmp(g_done[i], sig) == 0)
            return 1;
    return 0;
}

static void mark_done(const char *sig)
{
    if (g_done_n == g_done_cap) {
        g_done_cap = g_done_cap ? g_done_cap * 2 : 4096;
        g_done = (char **)realloc(g_done, sizeof(char *) * g_done_cap);
    }
    g_done[g_done_n++] = _strdup(sig);
}

/* _agent.log. The format string carries one %ld so callers can log a count. */
static void logline(const char *fmt, long n)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\_agent.log", g_dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, fmt, n);
        fclose(f);
    }
}

/* big-endian writers */
static void write_u2(FILE *f, unsigned v)
{
    fputc((v >> 8) & 0xff, f);
    fputc(v & 0xff, f);
}

static void write_u4(FILE *f, unsigned v)
{
    fputc((v >> 24) & 0xff, f);
    fputc((v >> 16) & 0xff, f);
    fputc((v >> 8) & 0xff, f);
    fputc(v & 0xff, f);
}

/* length-prefixed string */
static void write_str(FILE *f, const char *s)
{
    unsigned n = s ? (unsigned)strlen(s) : 0;
    write_u2(f, n);
    if (n)
        fwrite(s, 1, n, f);
}

static void dump_class(jvmtiEnv *jvmti, JNIEnv *jni, jclass klass, const char *sig)
{
    /*
     * File name from the signature: Lnet/badlion/foo/Bar; -> net.badlion.foo.Bar.
     * The filesystem is case-insensitive, so names differing only in case (aET
     * vs aEt) would collide and one would be lost. Append '_' after every
     * uppercase letter: the underscore positions encode which letters were
     * uppercase, so every case variant maps to a distinct lowercased filename.
     */
    char mangled[512];
    size_t out = 0;
    const char *p = sig + 1;   /* skip the leading 'L' */
    for (size_t i = 0; p[i] && p[i] != ';' && out < sizeof(mangled) - 2; i++) {
        char c = p[i];
        if (c == '/' || c == '$') {
            mangled[out++] = '.';
        } else {
            mangled[out++] = c;
            if (c >= 'A' && c <= 'Z')
                mangled[out++] = '_';
        }
    }
    mangled[out] = 0;

    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s.dump", g_dir, mangled);
    FILE *f = fopen(path, "wb");
    if (!f)
        return;

    fwrite("BLD3", 1, 4, f);
    write_str(f, mangled);

    /* access flags */
    jint mods = 0;
    (*jvmti)->GetClassModifiers(jvmti, klass, &mods);
    write_u2(f, (unsigned)mods);

    /* superclass */
    jclass sup = (*jni)->GetSuperclass(jni, klass);
    char *sup_sig = NULL;
    if (sup)
        (*jvmti)->GetClassSignature(jvmti, sup, &sup_sig, NULL);
    write_str(f, sup_sig ? sup_sig : "");
    if (sup_sig)
        (*jvmti)->Deallocate(jvmti, (unsigned char *)sup_sig);
    if (sup)
        (*jni)->DeleteLocalRef(jni, sup);

    /* interfaces */
    jint    iface_n = 0;
    jclass *ifaces = NULL;
    (*jvmti)->GetImplementedInterfaces(jvmti, klass, &iface_n, &ifaces);
    write_u2(f, (unsigned)iface_n);
    {
        jint j;
        for (j = 0; j < iface_n; j++) {
            char *isig = NULL;
            (*jvmti)->GetClassSignature(jvmti, ifaces[j], &isig, NULL);
            write_str(f, isig ? isig : "");
            if (isig)
                (*jvmti)->Deallocate(jvmti, (unsigned char *)isig);
            (*jni)->DeleteLocalRef(jni, ifaces[j]);
        }
    }
    if (ifaces)
        (*jvmti)->Deallocate(jvmti, (unsigned char *)ifaces);

    /* constant pool (plaintext, in classfile wire format) */
    jint cp_count = 0, cp_bytes = 0;
    unsigned char *cp = NULL;
    if ((*jvmti)->GetConstantPool(jvmti, klass, &cp_count, &cp_bytes, &cp) == JVMTI_ERROR_NONE && cp) {
        write_u2(f, (unsigned)cp_count);
        write_u4(f, (unsigned)cp_bytes);
        fwrite(cp, 1, (size_t)cp_bytes, f);
        (*jvmti)->Deallocate(jvmti, cp);
    } else {
        write_u2(f, 0);
        write_u4(f, 0);
    }

    /* fields: name, signature, flags */
    jint      field_n = 0;
    jfieldID *fields = NULL;
    (*jvmti)->GetClassFields(jvmti, klass, &field_n, &fields);
    write_u2(f, (unsigned)field_n);
    {
        jint j;
        for (j = 0; j < field_n; j++) {
            char *name = NULL, *fsig = NULL;
            (*jvmti)->GetFieldName(jvmti, klass, fields[j], &name, &fsig, NULL);
            jint flags = 0;
            (*jvmti)->GetFieldModifiers(jvmti, klass, fields[j], &flags);
            write_str(f, name ? name : "");
            write_str(f, fsig ? fsig : "");
            write_u2(f, (unsigned)flags);
            if (name) (*jvmti)->Deallocate(jvmti, (unsigned char *)name);
            if (fsig) (*jvmti)->Deallocate(jvmti, (unsigned char *)fsig);
        }
    }
    if (fields)
        (*jvmti)->Deallocate(jvmti, (unsigned char *)fields);

    /* methods: name, signature, flags, and bytecode */
    jint       method_n = 0;
    jmethodID *methods = NULL;
    (*jvmti)->GetClassMethods(jvmti, klass, &method_n, &methods);
    write_u2(f, (unsigned)method_n);
    {
        jint j;
        for (j = 0; j < method_n; j++) {
            char *name = NULL, *msig = NULL;
            (*jvmti)->GetMethodName(jvmti, methods[j], &name, &msig, NULL);
            jint flags = 0;
            (*jvmti)->GetMethodModifiers(jvmti, methods[j], &flags);
            write_str(f, name ? name : "");
            write_str(f, msig ? msig : "");
            write_u2(f, (unsigned)flags);

            jint           code_len = 0;
            unsigned char *code = NULL;
            if ((*jvmti)->GetBytecodes(jvmti, methods[j], &code_len, &code) == JVMTI_ERROR_NONE && code) {
                write_u4(f, (unsigned)code_len);
                fwrite(code, 1, (size_t)code_len, f);
                (*jvmti)->Deallocate(jvmti, code);
            } else {
                write_u4(f, 0xffffffffu);   /* native/abstract: no code */
            }

            if (name) (*jvmti)->Deallocate(jvmti, (unsigned char *)name);
            if (msig) (*jvmti)->Deallocate(jvmti, (unsigned char *)msig);
        }
    }
    if (methods)
        (*jvmti)->Deallocate(jvmti, (unsigned char *)methods);

    fclose(f);
    InterlockedIncrement(&g_done_count);
}

/* One scan of all loaded classes: dump each net.badlion.* class not yet done. */
static void pass(jvmtiEnv *jvmti, JNIEnv *jni)
{
    jint    n = 0;
    jclass *classes = NULL;
    if ((*jvmti)->GetLoadedClasses(jvmti, &n, &classes) != JVMTI_ERROR_NONE)
        return;

    jint k, seen = 0;
    for (k = 0; k < n; k++) {
        char *sig = NULL;
        if ((*jvmti)->GetClassSignature(jvmti, classes[k], &sig, NULL) == JVMTI_ERROR_NONE && sig) {
            if (strncmp(sig, "Lnet/badlion/", 13) == 0) {
                seen++;
                if (!is_done(sig)) {
                    mark_done(sig);
                    dump_class(jvmti, jni, classes[k], sig);
                }
            }
            (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
        }
        (*jni)->DeleteLocalRef(jni, classes[k]);
    }
    (*jvmti)->Deallocate(jvmti, (unsigned char *)classes);

    logline("pass: net/badlion loaded=%ld\n", (long)seen);
    logline("pass done, total dumped=%ld\n", (long)g_done_count);
}

/*
 * Worker thread: five passes over ~3 minutes, so classes loaded lazily as the
 * player opens menus / joins a world get picked up. (Early passes are slower to
 * let the UI finish loading.)
 */
static unsigned __stdcall worker(void *arg)
{
    (void)arg;
    JNIEnv *jni = NULL;
    (*g_vm)->AttachCurrentThreadAsDaemon(g_vm, (void **)&jni, NULL);
    int i;
    for (i = 0; i < 5; i++) {
        Sleep(i == 0 ? 25000 : (i < 3 ? 30000 : 45000));
        pass(g_jvmti, jni);
    }
    (*g_vm)->DetachCurrentThread(g_vm);
    return 0;
}

/* Start the worker once the VM is up (not in Agent_OnLoad, which runs too early). */
static void JNICALL OnVMInit(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread)
{
    (void)jvmti; (void)jni; (void)thread;
    logline("VMInit; starting worker%ld\n", 0);
    _beginthreadex(NULL, 0, worker, NULL, 0, NULL);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM *vm, char *options, void *reserved)
{
    (void)reserved;
    strncpy(g_dir, (options && options[0]) ? options : "C:\\badlion-dump", sizeof(g_dir) - 1);
    CreateDirectoryA(g_dir, NULL);
    g_vm = vm;
    logline("agent v3 loaded%ld\n", 0);

    if ((*vm)->GetEnv(vm, (void **)&g_jvmti, JVMTI_VERSION_1_2) != JNI_OK || !g_jvmti) {
        logline("GetEnv failed%ld\n", 0);
        return JNI_OK;
    }

    jvmtiCapabilities caps;
    memset(&caps, 0, sizeof(caps));
    caps.can_get_constant_pool = 1;
    caps.can_get_bytecodes = 1;
    caps.can_get_source_file_name = 1;
    if ((*g_jvmti)->AddCapabilities(g_jvmti, &caps) != JVMTI_ERROR_NONE) {
        logline("AddCapabilities failed%ld\n", 0);
        return JNI_OK;
    }

    jvmtiEventCallbacks cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.VMInit = &OnVMInit;
    (*g_jvmti)->SetEventCallbacks(g_jvmti, &cbs, sizeof(cbs));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti, JVMTI_ENABLE, JVMTI_EVENT_VM_INIT, NULL);
    logline("init ok%ld\n", 0);
    return JNI_OK;
}

JNIEXPORT void JNICALL Agent_OnUnload(JavaVM *vm)
{
    (void)vm;
}
