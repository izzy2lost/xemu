/*
 * DiscImageNative.kt: the game library reads CCI/CSO/ZSO and split images
 * (XbeMetadataReader) through x1box_disc.c.
 */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#include "x1box_disc.h"

typedef struct JniDisc {
    X1Disc *disc;
    unsigned n;
    int fds[X1BOX_DISC_MAX_PARTS];
} JniDisc;

JNIEXPORT jlong JNICALL
Java_com_izzy2lost_x1box_DiscImageNative_nativeOpen(JNIEnv *env, jclass cls, jintArray jfds)
{
    /* The descriptors are ours from here (ParcelFileDescriptor.detachFd). */
    const jsize n = (*env)->GetArrayLength(env, jfds);
    jint fds[X1BOX_DISC_MAX_PARTS];
    if (n <= 0 || n > X1BOX_DISC_MAX_PARTS) {
        return 0;
    }
    (*env)->GetIntArrayRegion(env, jfds, 0, n, fds);
    JniDisc *j = calloc(1, sizeof(*j));
    if (j) {
        j->n = (unsigned)n;
        for (jsize i = 0; i < n; i++) {
            j->fds[i] = fds[i];
        }
        j->disc = x1box_disc_open_fds(j->fds, j->n, NULL, 0);
    }
    if (!j || !j->disc) {
        for (jsize i = 0; i < n; i++) {
            close(fds[i]);
        }
        free(j);
        return 0;
    }
    return (jlong)(intptr_t)j;
}

JNIEXPORT jlong JNICALL
Java_com_izzy2lost_x1box_DiscImageNative_nativeSize(JNIEnv *env, jclass cls, jlong h)
{
    return (jlong)x1box_disc_size(((JniDisc *)(intptr_t)h)->disc);
}

JNIEXPORT jboolean JNICALL
Java_com_izzy2lost_x1box_DiscImageNative_nativeRead(JNIEnv *env, jclass cls, jlong h,
                                                    jlong off, jbyteArray out)
{
    const jsize len = (*env)->GetArrayLength(env, out);
    jbyte *buf = (*env)->GetByteArrayElements(env, out, NULL);
    if (!buf) {
        return JNI_FALSE;
    }
    const bool ok = off >= 0 &&
                    x1box_disc_read(((JniDisc *)(intptr_t)h)->disc, (uint64_t)off, buf, (size_t)len);
    (*env)->ReleaseByteArrayElements(env, out, buf, ok ? 0 : JNI_ABORT);
    return ok ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_DiscImageNative_nativeClose(JNIEnv *env, jclass cls, jlong h)
{
    JniDisc *j = (JniDisc *)(intptr_t)h;
    if (j) {
        x1box_disc_close(j->disc);
        for (unsigned i = 0; i < j->n; i++) {
            close(j->fds[i]);
        }
        free(j);
    }
}
