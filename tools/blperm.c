/*
 * blperm.c  --  capture getWebPermissions() to learn the premium format
 * =====================================================================
 *
 * A small read-only capture agent (same shape as blhook2.c) that redirects the
 * native net.badlion.client.Wrapper.getWebPermissions() via NativeMethodBind,
 * calls the real one, and dumps its JSON return. This is how the Premium+
 * permission format ("insider" / "premiumplus") was discovered before the
 * unlock in src/blunlock.c learned to inject those strings. It passes the real
 * result through unchanged.
 *
 * Each call writes "webperm_<n>.json" (the return) and a line to _perm.log.
 */

#include <jvmti.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

static char      g_dir[MAX_PATH] = {0};
static jvmtiEnv *g_jvmti = NULL;

typedef jstring (JNICALL *fn_void_to_string)(JNIEnv *, jobject);
static fn_void_to_string o_webperm = NULL;

static volatile long g_seq = 0;

static void logmsg(const char *msg)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\_perm.log", g_dir);
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
    }
}

/* Write a JSON string to "<tag>_<n>.json". */
static void blob(const char *tag, int n, const char *data)
{
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s\\%s_%d.json", g_dir, tag, n);
    FILE *f = fopen(path, "wb");
    if (f) {
        if (data)
            fputs(data, f);
        fclose(f);
    }
}

static jstring JNICALL h_webperm(JNIEnv *env, jobject self)
{
    jstring r = o_webperm ? o_webperm(env, self) : NULL;
    int n = (int)InterlockedIncrement(&g_seq);

    if (r) {
        const char *c = (*env)->GetStringUTFChars(env, r, NULL);
        if (c) {
            blob("webperm", n, c);
            char line[128];
            snprintf(line, sizeof(line), "getWebPermissions #%d len=%zu", n, strlen(c));
            logmsg(line);
            (*env)->ReleaseStringUTFChars(env, r, c);
        }
    } else {
        logmsg("getWebPermissions -> null");
    }
    return r;
}

static void JNICALL OnBind(jvmtiEnv *jvmti, JNIEnv *jni, jthread thread,
                           jmethodID method, void *addr, void **new_addr)
{
    (void)jni; (void)thread;
    char *name = NULL, *sig = NULL;

    if ((*jvmti)->GetMethodName(jvmti, method, &name, &sig, NULL) == JVMTI_ERROR_NONE && name) {
        if (!strcmp(name, "getWebPermissions")) {
            o_webperm = (fn_void_to_string)addr;
            *new_addr = (void *)&h_webperm;
            logmsg("hooked getWebPermissions");
        }
    }

    if (name) (*jvmti)->Deallocate(jvmti, (unsigned char *)name);
    if (sig)  (*jvmti)->Deallocate(jvmti, (unsigned char *)sig);
}

JNIEXPORT jint JNICALL Agent_OnLoad(JavaVM *vm, char *options, void *reserved)
{
    (void)reserved;
    strncpy(g_dir, (options && options[0]) ? options : "C:\\badlion-probe", sizeof(g_dir) - 1);
    CreateDirectoryA(g_dir, NULL);
    logmsg("perm capture loaded");

    if ((*vm)->GetEnv(vm, (void **)&g_jvmti, JVMTI_VERSION_1_2) != JNI_OK)
        return JNI_OK;

    jvmtiCapabilities caps;
    memset(&caps, 0, sizeof(caps));
    caps.can_generate_native_method_bind_events = 1;
    (*g_jvmti)->AddCapabilities(g_jvmti, &caps);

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
