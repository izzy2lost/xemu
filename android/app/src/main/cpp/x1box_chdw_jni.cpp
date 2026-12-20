/*
 * The game library's CHD writer (ChdWriterNative.kt): CHDBOY's CHD v5
 * encoder (chdboy/), run straight on two SAF descriptors so nothing is
 * staged: a disc image needs only the room its CHD takes.
 *
 * Written as chdman createdvd would (a flat image, "DVD" metadata), with
 * zstd and 128 KiB hunks: what both cores' CHD readers (x1box_chd.c)
 * expect, and the same as CHDBOY's own output.
 */
#include "chdboy/chd_write.h"
#include "chdboy/fd_registry.h"

#include <android/log.h>
#include <jni.h>
#include <unistd.h>

#include <atomic>
#include <string>

namespace
{
std::atomic<bool> g_running{ false };
std::atomic<bool> g_cancel{ false };
}

extern "C" {

/*
 * Writes the image read from srcFd as a CHD into dstFd. Both descriptors
 * become this call's, and are closed before it returns. The name is only
 * for the log. progress is called as (bytes done, bytes total) on this
 * thread, at most once a percent.
 *
 * Returns null on success, "cancelled" when nativeCancel stopped it, else
 * why it failed. A failed or cancelled run leaves a partial output for the
 * caller to delete.
 */
JNIEXPORT jstring JNICALL
Java_com_izzy2lost_x1box_ChdWriterNative_nativeConvert(JNIEnv* env, jobject, jint srcFd, jint dstFd,
	jstring jname, jobject progress)
{
	bool expected = false;
	if (!g_running.compare_exchange_strong(expected, true))
	{
		close(srcFd);
		close(dstFd);
		return env->NewStringUTF("A CHD conversion is already running");
	}
	g_cancel = false;

	std::string name = "image.iso";
	if (jname)
	{
		const char* chars = env->GetStringUTFChars(jname, nullptr);
		if (chars)
		{
			name = chars;
			env->ReleaseStringUTFChars(jname, chars);
		}
	}

	jmethodID on_progress = nullptr;
	if (progress)
	{
		jclass cls = env->GetObjectClass(progress);
		on_progress = env->GetMethodID(cls, "onProgress", "(JJ)V");
		env->DeleteLocalRef(cls);
	}

	const int session = chdboy::open_session();
	/* .iso: the writer adds createdvd's "DVD" tag by the source's extension */
	std::string src = chdboy::bind_fd(session, srcFd, "disc.iso");
	if (src.empty())
	{
		close(srcFd);
	}
	std::string dst = chdboy::bind_fd(session, dstFd, "disc.chd");
	if (dst.empty())
	{
		close(dstFd);
	}

	__android_log_print(ANDROID_LOG_INFO, "x1box-chd", "writing a CHD of %s", name.c_str());
	chdboy::create_result result;
	if (src.empty() || dst.empty())
	{
		result.error = "Could not open the image";
	}
	else
	{
		chdboy::create_options options;
		options.compressor = chdboy::codec::zstd;
		options.hunk_bytes = 128 * 1024;

		int last_permille = -1;
		result = chdboy::create_chd(src, dst, options,
			[&](uint64_t done, uint64_t total, uint64_t)
			{
				const int permille = total ? static_cast<int>(done * 1000 / total) : 0;
				if (on_progress && permille / 10 != last_permille / 10)
				{
					last_permille = permille;
					env->CallVoidMethod(progress, on_progress, static_cast<jlong>(done),
						static_cast<jlong>(total));
					if (env->ExceptionCheck())
					{
						env->ExceptionClear();
					}
				}
				return !g_cancel.load();
			});
	}

	chdboy::close_session(session);
	g_running = false;

	if (result.success)
	{
		return nullptr;
	}
	if (result.cancelled)
	{
		return env->NewStringUTF("cancelled");
	}
	return env->NewStringUTF(result.error.empty() ? "Conversion failed" : result.error.c_str());
}

/* Stops the running conversion at its next batch of hunks. */
JNIEXPORT void JNICALL
Java_com_izzy2lost_x1box_ChdWriterNative_nativeCancel(JNIEnv*, jobject)
{
	g_cancel = true;
}
}
