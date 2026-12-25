/* BearLive Android JNI 桥接（仅 Android 构建编入，主机 .so 不带）。
 * 把 C ABI（bearlive.h）映射成 com.bearweb.live.BearLive 的 Java 方法。
 * 类名/字段名必须与 BearLive.java 保持一致。 */
#ifdef __ANDROID__
#include <jni.h>
#include <string.h>
#include "bearlive.h"

static jstring jstr_or_null(JNIEnv *env, const char *s) {
    return s ? (*env)->NewStringUTF(env, s) : NULL;
}

JNIEXPORT jstring JNICALL
Java_com_bearweb_live_BearLive_version(JNIEnv *env, jclass cls) {
    (void)cls;
    return jstr_or_null(env, bear_live_version());
}

JNIEXPORT jint JNICALL
Java_com_bearweb_live_BearLive_setFeeds(JNIEnv *env, jclass cls, jstring jlines) {
    (void)cls;
    const char *lines = NULL;
    int got = 0;
    if (jlines) {
        lines = (*env)->GetStringUTFChars(env, jlines, NULL);
        if (!lines) return -1;   /* 取串失败：不改内置源 */
        got = 1;
    }
    int rc = bear_live_set_feeds(lines);
    if (got) (*env)->ReleaseStringUTFChars(env, jlines, lines);
    return rc;
}

JNIEXPORT jobject JNICALL
Java_com_bearweb_live_BearLive_search(JNIEnv *env, jclass cls,
                                      jstring jq, jint limit, jint fetchN) {
    (void)cls;
    const char *q = NULL;
    int got_q = 0;
    if (jq) {
        q = (*env)->GetStringUTFChars(env, jq, NULL);
        if (!q) return NULL;     /* 取串失败：不构造结果 */
        got_q = 1;
    }

    BLResult r;
    int rc = bear_live_search(q, (int)limit, (int)fetchN, &r);
    if (got_q) (*env)->ReleaseStringUTFChars(env, jq, q);
    if (rc != 0) { bear_live_free(&r); return NULL; }

    jclass resCls  = (*env)->FindClass(env, "com/bearweb/live/BearLive$Result");
    jclass itemCls = (*env)->FindClass(env, "com/bearweb/live/BearLive$Item");
    if (!resCls || !itemCls) { bear_live_free(&r); return NULL; }

    jmethodID resCtor  = (*env)->GetMethodID(env, resCls,  "<init>", "()V");
    jmethodID itemCtor = (*env)->GetMethodID(env, itemCls, "<init>", "()V");
    if (!resCtor || !itemCtor) { bear_live_free(&r); return NULL; }

    /* 缓存字段 ID，避免结果循环内重复反射查找 */
    jfieldID fMatched = (*env)->GetFieldID(env, resCls, "matched", "I");
    jfieldID fFeeds   = (*env)->GetFieldID(env, resCls, "feeds", "I");
    jfieldID fDocs    = (*env)->GetFieldID(env, resCls, "docs", "I");
    jfieldID fFeedMs  = (*env)->GetFieldID(env, resCls, "feedMs", "J");
    jfieldID fMs      = (*env)->GetFieldID(env, resCls, "ms", "J");
    jfieldID fItems   = (*env)->GetFieldID(env, resCls, "items", "[Lcom/bearweb/live/BearLive$Item;");

    jfieldID fTitle   = (*env)->GetFieldID(env, itemCls, "title",   "Ljava/lang/String;");
    jfieldID fUrl     = (*env)->GetFieldID(env, itemCls, "url",     "Ljava/lang/String;");
    jfieldID fSite    = (*env)->GetFieldID(env, itemCls, "site",    "Ljava/lang/String;");
    jfieldID fDate    = (*env)->GetFieldID(env, itemCls, "date",    "Ljava/lang/String;");
    jfieldID fSnippet = (*env)->GetFieldID(env, itemCls, "snippet", "Ljava/lang/String;");
    jfieldID fScore   = (*env)->GetFieldID(env, itemCls, "score",   "I");

    jobject res = (*env)->NewObject(env, resCls, resCtor);
    if (!res) { bear_live_free(&r); return NULL; }

    (*env)->SetIntField(env, res, fMatched, r.matched);
    (*env)->SetIntField(env, res, fFeeds,   r.feeds);
    (*env)->SetIntField(env, res, fDocs,    r.docs);
    (*env)->SetLongField(env, res, fFeedMs, (jlong)r.feed_ms);
    (*env)->SetLongField(env, res, fMs,     (jlong)r.ms);

    jint n = r.items ? (jint)r.n : 0;   /* items 空指针防御 */
    jobjectArray arr = (*env)->NewObjectArray(env, n, itemCls, NULL);
    if (arr) {
        for (jint i = 0; i < n; i++) {
            jobject it = (*env)->NewObject(env, itemCls, itemCtor);
            if (!it) continue;
            (*env)->SetObjectField(env, it, fTitle,   jstr_or_null(env, r.items[i].title));
            (*env)->SetObjectField(env, it, fUrl,     jstr_or_null(env, r.items[i].url));
            (*env)->SetObjectField(env, it, fSite,    jstr_or_null(env, r.items[i].site));
            (*env)->SetObjectField(env, it, fDate,    jstr_or_null(env, r.items[i].date));
            (*env)->SetObjectField(env, it, fSnippet, jstr_or_null(env, r.items[i].snippet));
            (*env)->SetIntField(env,  it, fScore,     r.items[i].score);
            (*env)->SetObjectArrayElement(env, arr, i, it);
            (*env)->DeleteLocalRef(env, it);
        }
        (*env)->SetObjectField(env, res, fItems, arr);
    }

    bear_live_free(&r);
    (*env)->DeleteLocalRef(env, itemCls);
    (*env)->DeleteLocalRef(env, resCls);
    return res;
}
#endif /* __ANDROID__ */
