/*
 * blhook2.c  --  capture Badlion's cosmetic native methods (read-only agent)
 * ===========================================================================
 *
 * Redirects a few of the native cosmetic methods on net.badlion.client.Wrapper
 * via the JVMTI NativeMethodBind event, CALLS THE REAL ONE, and logs its input
 * and output, then returns the real result unchanged. This is how the exact
 * JSON shapes (getStoreItems catalog, getAvailableCosmetics owned list, the
 * enableCosmetic argument, ...) were captured before writing the unlock in
 * src/blunlock.c. It observes only -- it never fakes a result.
 *
 * Each captured call writes two files to the data dir: "<tag>_<n>.json" (the
 * argument) and "<tag>_ret_<n>.json" (the return), plus a line to _hook.log.
 */

#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static char      g_dir[MAX_PATH] = {0};
static jvmtiEnv *g_jvmti = NULL;

typedef jstring (JNICALL *fn_string_to_string)(JNIEnv *, jobject, jstring);
typedef jstring (JNICALL *fn_void_to_string)  (JNIEnv *, jobject);

/* the real methods we call through to (o_ = "original") */
static fn_string_to_string o_getAvail = NULL, o_checkBulk = NULL, o_enable = NULL;
static fn_void_to_string    o_getStore = NULL;

static volatile long g_seq = 0;   /* capture counter */

static void logmsg(const char *msg)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\_hook.log", g_dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

/* Write raw bytes to "<stem>_<n>.json". */
static void blob(const char *stem, int n, const char *data, size_t len)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s_%d.json", g_dir, stem, n);
    FILE *f = fopen(path, "wb");
    if (f) {
        if (data && len)
            fwrite(data, 1, len, f);
        fclose(f);
    }
}

/* Record one call: dump the argument and the return, and log their lengths. */
static void capture(JNIEnv *env, const char *tag, jstring arg, jstring result)
{
    int n = (int)InterlockedIncrement(&g_seq);
    char line[256];

    if (arg) {
        const char *a = (*env)->GetStringUTFChars(env, arg, NULL);
        if (a) {
            blob(tag, n, a, strlen(a));
            snprintf(line, sizeof(line), "%s #%d arg_len=%zu", tag, n, strlen(a));
            logmsg(line);
            (*env)->ReleaseStringUTFChars(env, arg, a);
        }
    } else {
        snprintf(line, sizeof(line), "%s #%d arg=none", tag, n);
        logmsg(line);
    }

    if (result) {
        const char *r = (*env)->GetStringUTFChars(env, result, NULL);
        if (r) {
            char ret_stem[64];
            snprintf(ret_stem, sizeof(ret_stem), "%s_ret", tag);
            blob(ret_stem, n, r, strlen(r));
            snprintf(line, sizeof(line), "%s #%d ret_len=%zu", tag, n, strlen(r));
            logmsg(line);
            (*env)->ReleaseStringUTFChars(env, result, r);
        }
    } else {
        snprintf(line, sizeof(line), "%s #%d ret=null", tag, n);
        logmsg(line);
    }
}

/* One hook per captured method: call the real one, record it, return it as-is. */
static jstring JNICALL h_getAvail(JNIEnv *env, jobject self, jstring arg)
{
    jstring r = o_getAvail ? o_getAvail(env, self, arg) : NULL;
    capture(env, "avail", arg, r);
    return r;
}
static jstring JNICALL h_checkBulk(JNIEnv *env, jobject self, jstring arg)
{
    jstring r = o_checkBulk ? o_checkBulk(env, self, arg) : NULL;
    capture(env, "bulk", arg, r);
    return r;
}
static jstring JNICALL h_enable(JNIEnv *env, jobject self, jstring arg)
{
    jstring r = o_enable ? o_enable(env, self, arg) : NULL;
    capture(env, "enable", arg, r);
    return r;
}
static jstring JNICALL h_getStore(JNIEnv *env, jobject self)
{
    jstring r = o_getStore ? o_getStore(env, self) : NULL;
    capture(env, "store", NULL, r);
    return r;
}

static void JNICALL OnBind(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread,
                           jmethodID method, void *addr, void **new_addr)
{
    (void)jni; (void)thread;
    char *name = NULL, *sig = NULL;

    if ((*jvmti)->GetMethodName(jvmti, method, &name, &sig, NULL) == JVMTI_ERROR_NONE && name) {
        char line[256];
        if (!strcmp(name, "getAvailableCosmetics")) { o_getAvail  = (fn_string_to_string)addr; *new_addr = (void *)&h_getAvail;  snprintf(line, sizeof(line), "hook %s", name); logmsg(line); }
        else if (!strcmp(name, "checkCosmeticsBulk")) { o_checkBulk = (fn_string_to_string)addr; *new_addr = (void *)&h_checkBulk; snprintf(line, sizeof(line), "hook %s", name); logmsg(line); }
        else if (!strcmp(name, "enableCosmetic"))     { o_enable    = (fn_string_to_string)addr; *new_addr = (void *)&h_enable;    snprintf(line, sizeof(line), "hook %s", name); logmsg(line); }
        else if (!strcmp(name, "getStoreItems"))      { o_getStore  = (fn_void_to_string)addr;    *new_addr = (void *)&h_getStore;  snprintf(line, sizeof(line), "hook %s", name); logmsg(line); }
    }

    if (name) (*jvmti)->Deallocate(jvmti, (unsigned char *)name);
    if (sig)  (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM *vm, char *options, void *reserved)
{
    (void)reserved;
    strncpy(g_dir, (options && options[0]) ? options : "C:\\badlion-dump", sizeof(g_dir) - 1);
    CreateDirectoryA(g_dir, NULL);
    logmsg("capture2 loaded");

    if ((*vm)->GetEnv(vm, (void **)&g_jvmti, JVMTI_VERSION_1_2) != JNI_OK || !g_jvmti) {
        logmsg("GetEnv failed");
        return JNI_OK;
    }

    jvmtiCapabilities caps;
    memset(&caps, 0, sizeof(caps));
    caps.can_generate_native_method_bind_events = 1;
    if ((*g_jvmti)->AddCapabilities(g_jvmti, &caps) != JVMTI_ERROR_NONE) {
        logmsg("AddCaps failed");
        return JNI_OK;
    }

    jvmtiEventCallbacks cb;
    memset(&cb, 0, sizeof(cb));
    cb.NativeMethodBind = &OnBind;
    (*g_jvmti)->SetEventCallbacks(g_jvmti, &cb, sizeof(cb));
    (*g_jvmti)->SetEventNotificationMode(g_jvmti, JVMTI_ENABLE, JVMTI_EVENT_NATIVE_METHOD_BIND, NULL);
    logmsg("armed");
    return JNI_OK;
}

JNIEXPORT void JNICALL Agent_OnUnload(JavaVM *vm)
{
    (void)vm;
}
