#include <jni.h>

#include <stdio.h>

#include "agebootpatch.h"

JNIEXPORT jstring JNICALL
Java_dev_age_controller_BootPatcher_nativePatch(JNIEnv *env, jclass clazz,
                                                jstring input_path,
                                                jstring output_path)
{
    const char *input = NULL;
    const char *output = NULL;
    char error[512];
    jstring result = NULL;
    int status;

    (void)clazz;
    if (!input_path || !output_path)
        return (*env)->NewStringUTF(env, "missing input or output path");

    input = (*env)->GetStringUTFChars(env, input_path, NULL);
    if (!input)
        return (*env)->NewStringUTF(env, "cannot read input path");
    output = (*env)->GetStringUTFChars(env, output_path, NULL);
    if (!output) {
        (*env)->ReleaseStringUTFChars(env, input_path, input);
        return (*env)->NewStringUTF(env, "cannot read output path");
    }

    error[0] = '\0';
    status = agebootpatch_patch_file_embedded(input, output,
                                              error, sizeof(error));
    (*env)->ReleaseStringUTFChars(env, output_path, output);
    (*env)->ReleaseStringUTFChars(env, input_path, input);

    if (status == AGEBOOTPATCH_OK)
        return NULL;
    if (error[0] == '\0')
        (void)snprintf(error, sizeof(error),
                       "AGE boot patch failed (status %d)", status);
    result = (*env)->NewStringUTF(env, error);
    return result;
}
