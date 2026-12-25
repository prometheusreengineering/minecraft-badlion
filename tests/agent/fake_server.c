/*
 * The native side of the fake Wrapper: what Badlion's own DLL is in the game. Each method asks FakeServer.answer
 * (Java) what the server says, so a test sees every call the agent let through.
 */
#include <jni.h>

static jstring ask(JNIEnv *env, const char *method, jstring arg)
{
    jclass cls = (*env)->FindClass(env, "FakeServer");
    if (!cls)
        return NULL;
    jmethodID answer = (*env)->GetStaticMethodID(env, cls, "answer",
                                                 "(Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;");
    jstring name = answer ? (*env)->NewStringUTF(env, method) : NULL;
    return name ? (jstring)(*env)->CallStaticObjectMethod(env, cls, answer, name, arg) : NULL;
}

#define NO_ARG(cls, method) \
    JNIEXPORT jstring JNICALL Java_net_badlion_client_##cls##_##method(JNIEnv *env, jobject self) \
    { (void)self; return ask(env, #method, NULL); }
#define ONE_ARG(cls, method) \
    JNIEXPORT jstring JNICALL Java_net_badlion_client_##cls##_##method(JNIEnv *env, jobject self, jstring arg) \
    { (void)self; return ask(env, #method, arg); }

ONE_ARG(Wrapper, getAvailableCosmetics)
NO_ARG(Wrapper, getStoreItems)
NO_ARG(Wrapper, getWebPermissions)
ONE_ARG(Wrapper, enableCosmetic)
ONE_ARG(Wrapper, disableCosmetic)
ONE_ARG(Wrapper, enableCosmeticsBulk)
ONE_ARG(Wrapper, disableCosmeticBulk)
ONE_ARG(Wrapper, updateCosmetic)
ONE_ARG(Wrapper, getMenu)

ONE_ARG(ChangedWrapper, getAvailableCosmetics)
NO_ARG(ChangedWrapper, getWebPermissions)
