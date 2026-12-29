// libimage.so: the launcher asks what a disc image is without loading the game (GameImage.java).
#include <jni.h>

#include <mutex>
#include <string>

#include "disc.h"
#include "texts.h"

// The texts of an application in its language (Texts.java), one by one
static void take_texts(JNIEnv *env, jobjectArray texts)
{
    for (jsize i = 0; texts && i < env->GetArrayLength(texts) && i < (jsize)Text::COUNT; i++) {
        jstring one = (jstring)env->GetObjectArrayElement(texts, i);
        if (const char *chars = env->GetStringUTFChars(one, nullptr)) {
            g_texts[i] = chars;
            env->ReleaseStringUTFChars(one, chars);
        }
        env->DeleteLocalRef(one);
    }
}

static std::string path_of(JNIEnv *env, jbyteArray name)
{
    std::string path((size_t)env->GetArrayLength(name), '\0');
    env->GetByteArrayRegion(name, 0, (jsize)path.size(), (jbyte *)&path[0]);
    return path;
}

// The path is in UTF-8. The disc's serial alone, "" if there is none.
extern "C" JNIEXPORT jstring JNICALL Java_dev_nfs3ps1_port_GameImage_nativeSerial(JNIEnv *env, jclass, jbyteArray name)
{
    std::string serial, why;
    if (Disc *disc = disc_open(path_of(env, name).c_str(), why)) {
        disc_serial(disc, serial);
        disc_close(disc);
    }
    return env->NewStringUTF(serial.c_str());
}

// The path is in UTF-8, the texts may be null. Gives the edition's number, its serial, the reason if it cannot be played, "1" if the sound of the movies is there.
extern "C" JNIEXPORT jobjectArray JNICALL Java_dev_nfs3ps1_port_GameImage_nativeCheck(JNIEnv *env, jclass, jbyteArray name, jobjectArray texts)
{
    static std::mutex one_by_one;
    std::lock_guard<std::mutex> lock(one_by_one);
    std::string path = path_of(env, name), serial, why;
    take_texts(env, texts);
    Edition edition = Edition::DAMAGED;
    bool whole = false;
    if (Disc *disc = disc_open(path.c_str(), why)) {
        edition = disc_edition(disc, serial, why);
        whole = disc_whole(disc);
        disc_close(disc);
    }
    jobjectArray answer = env->NewObjectArray(4, env->FindClass("java/lang/String"), nullptr);
    const std::string parts[4] = {std::to_string((int)edition), serial, why, whole ? "1" : "0"};
    for (int i = 0; answer && i < 4; i++)
        env->SetObjectArrayElement(answer, i, env->NewStringUTF(parts[i].c_str()));
    return answer;
}
