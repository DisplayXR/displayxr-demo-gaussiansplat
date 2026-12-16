// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "android_places.h"

#include "desktop_places.h"  // the Source::tag values (kSourceSamples, kSourceRecent, kSourceFolder)
#include "library_cache.h"   // ThumbnailKey
#include "sample_splats.h"

#include <android/log.h>
#include <sys/stat.h>

#include <cstdlib>
#include <sstream>

#define PLACES_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "gausssplat_vk_android", __VA_ARGS__)
#define PLACES_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "gausssplat_vk_android", __VA_ARGS__)

namespace gsbrowser {

using namespace dxr::library;  // library_cache.h
namespace {

// The Item::sources bits, as on the desktop (desktop_places.cpp).
constexpr int kBitSamples = 0;
constexpr int kBitRecent = 1;
constexpr int kBitFirstFolder = 2;

bool
IsFile(const std::string &path)
{
	struct stat st {};
	return !path.empty() && stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

std::vector<std::string>
SplitTabs(const std::string &line)
{
	std::vector<std::string> out;
	size_t at = 0;
	while (true) {
		const size_t tab = line.find('\t', at);
		out.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
		if (tab == std::string::npos) break;
		at = tab + 1;
	}
	return out;
}

int64_t
ToInt64(const std::string &s, int64_t fallback)
{
	if (s.empty()) return fallback;
	char *end = nullptr;
	const long long v = std::strtoll(s.c_str(), &end, 10);
	return end != nullptr && *end == '\0' ? (int64_t)v : fallback;
}

// A user scene row: R / S <uri> <size> <mtime ms> <name>.
bool
SceneEntry(const std::vector<std::string> &f, const std::string &thumbsDir, SplatEntry &e)
{
	if (f.size() < 5 || f[1].empty() || f[4].empty()) return false;
	e.uri = f[1];
	e.bytes = ToInt64(f[2], -1);
	const int64_t mtimeMs = ToInt64(f[3], 0);
	e.modified = mtimeMs > 0 ? mtimeMs / 1000 : 0;
	e.name = f[4];
	if (!thumbsDir.empty() && e.bytes >= 0) {
		const std::string thumb = thumbsDir + "/" + ThumbnailFileName(ThumbnailKey(e.uri, e.bytes, mtimeMs));
		if (IsFile(thumb)) e.thumb = thumb;
	}
	return true;
}

std::string
CallListing(JavaVM *vm, jobject activity)
{
	if (vm == nullptr || activity == nullptr) return std::string();
	JNIEnv *env = nullptr;
	bool attached = false;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return std::string();
		attached = true;
	}
	std::string out;
	// GetObjectClass, not FindClass: a native thread's class loader does not see the app's.
	jclass cls = env->GetObjectClass(activity);
	jmethodID mid = cls != nullptr ? env->GetMethodID(cls, "libraryListing", "()Ljava/lang/String;") : nullptr;
	if (mid != nullptr) {
		jstring s = (jstring)env->CallObjectMethod(activity, mid);
		if (env->ExceptionCheck()) {
			env->ExceptionClear();
			PLACES_LOGW("browser: libraryListing() threw; listing the samples only");
		} else if (s != nullptr) {
			const char *chars = env->GetStringUTFChars(s, nullptr);
			if (chars != nullptr) {
				out = chars;
				env->ReleaseStringUTFChars(s, chars);
			}
			env->DeleteLocalRef(s);
		}
	} else if (env->ExceptionCheck()) {
		env->ExceptionClear();
	}
	if (cls != nullptr) env->DeleteLocalRef(cls);
	if (attached) vm->DetachCurrentThread();
	return out;
}

} // namespace

bool
IsDocumentUri(const std::string &uri)
{
	return uri.rfind("content://", 0) == 0;
}

void
ParseAndroidListing(const std::string &listing, const std::string &thumbsDir, std::vector<SplatEntry> &entries,
                    std::vector<dxr::browser::Source> &sources)
{
	dxr::browser::Source recent;
	recent.name = "Recent";
	recent.bit = kBitRecent;
	recent.byOrder = true;
	recent.tag = kSourceRecent;
	sources.push_back(recent);

	int recentOrder = 0;
	int folder = -1;  // the index of the last folder row
	int folderOrder = 0;
	std::istringstream in(listing);
	std::string line;
	while (std::getline(in, line)) {
		if (line.empty()) continue;
		const std::vector<std::string> f = SplitTabs(line);
		if (f[0] == "R") {
			SplatEntry e;
			if (!SceneEntry(f, thumbsDir, e)) continue;
			e.sources = 1ull << kBitRecent;
			e.order = recentOrder++;
			e.key = "recent";
			entries.push_back(std::move(e));
		} else if (f[0] == "F" && f.size() >= 3) {
			// The desktop's limit; past 62 the bits would run out anyway.
			if (folder + 1 >= (int)kMaxFolders) continue;
			++folder;
			folderOrder = 0;
			dxr::browser::Source s;
			s.name = f[2].empty() ? std::string("Folder") : f[2];
			if (f[1] != "1") s.name += " (unavailable)";  // permission lost, or the folder is gone
			s.bit = kBitFirstFolder + folder;
			s.byOrder = true;
			s.tag = kSourceFolder + folder;
			sources.push_back(s);
		} else if (f[0] == "S" && folder >= 0) {
			SplatEntry e;
			if (!SceneEntry(f, thumbsDir, e)) continue;
			e.sources = 1ull << (kBitFirstFolder + folder);
			e.order = folderOrder++;
			e.key = "folder:" + std::to_string(folder);
			entries.push_back(std::move(e));
		}
	}
}

Catalog
AndroidPlacesCatalog(JavaVM *vm, jobject activity, std::string thumbsDir)
{
	return [vm, activity, thumbsDir](std::vector<SplatEntry> &entries, std::vector<dxr::browser::Source> &sources) {
		entries.clear();
		sources.clear();
		dxr::browser::Source samples;
		samples.name = "Samples";
		samples.bit = kBitSamples;
		samples.byOrder = true;
		samples.tag = kSourceSamples;
		sources.push_back(samples);
		for (int i = 0; i < kSampleSplatCount; ++i) {
			const std::string file = kSampleSplats[i].file;
			const size_t dot = file.rfind('.');
			SplatEntry e;
			e.name = file;
			e.title = kSampleSplats[i].title;
			e.uri = file;  // the APK asset
			e.thumb = "thumbs/" + (dot == std::string::npos ? file : file.substr(0, dot)) + "_2x1.png";
			e.sources = 1ull << kBitSamples;
			e.order = i;
			e.key = "samples";
			entries.push_back(std::move(e));
		}
		const std::string listing = CallListing(vm, activity);
		ParseAndroidListing(listing, thumbsDir, entries, sources);
		PLACES_LOGI("browser: listed %zu scene(s) in %zu place(s)", entries.size(), sources.size());
	};
}

bool
CallActivityIntMethod(JavaVM *vm, jobject activity, const char *name, int value)
{
	if (vm == nullptr || activity == nullptr) return false;
	JNIEnv *env = nullptr;
	bool attached = false;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
		attached = true;
	}
	bool ok = false;
	jclass cls = env->GetObjectClass(activity);
	jmethodID mid = cls != nullptr ? env->GetMethodID(cls, name, "(I)V") : nullptr;
	if (mid != nullptr) {
		env->CallVoidMethod(activity, mid, (jint)value);
		ok = !env->ExceptionCheck();
	}
	if (env->ExceptionCheck()) env->ExceptionClear();
	if (cls != nullptr) env->DeleteLocalRef(cls);
	if (attached) vm->DetachCurrentThread();
	return ok;
}

bool
CallActivityStringMethod(JavaVM *vm, jobject activity, const char *name, const std::string &value)
{
	if (vm == nullptr || activity == nullptr) return false;
	JNIEnv *env = nullptr;
	bool attached = false;
	if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if (vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return false;
		attached = true;
	}
	bool ok = false;
	jclass cls = env->GetObjectClass(activity);
	jmethodID mid = cls != nullptr ? env->GetMethodID(cls, name, "(Ljava/lang/String;)V") : nullptr;
	jstring arg = env->NewStringUTF(value.c_str());
	if (mid != nullptr && arg != nullptr) {
		env->CallVoidMethod(activity, mid, arg);
		ok = !env->ExceptionCheck();
	}
	if (env->ExceptionCheck()) env->ExceptionClear();
	if (arg != nullptr) env->DeleteLocalRef(arg);
	if (cls != nullptr) env->DeleteLocalRef(cls);
	if (attached) vm->DetachCurrentThread();
	return ok;
}

} // namespace gsbrowser
