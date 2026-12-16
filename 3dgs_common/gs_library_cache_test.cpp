// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Self-check for browser/library_cache.h: the thumbnail key (stable, and a new
 *         key for a replaced file), the thumbnail cache limit and its eviction order,
 *         display-name sanitising, and the Android copy-eviction plan. No Vulkan: one
 *         console exe, exit 0 = every case passed.
 */

#include "browser/library_cache.h"

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string &what)
{
	++g_checks;
	std::printf("  %s  %s\n", cond ? "ok  " : "FAIL", what.c_str());
	if (!cond) ++g_failures;
}

void Touch(const fs::path &p, int ageSeconds)
{
	std::ofstream(p) << "x";
	const auto t = fs::file_time_type::clock::now() - std::chrono::seconds(ageSeconds);
	fs::last_write_time(p, t);
}

size_t CountPngs(const fs::path &dir)
{
	size_t n = 0;
	for (const auto &e : fs::directory_iterator(dir)) n += e.path().extension() == ".png";
	return n;
}

} // namespace

int main()
{
	using namespace dxr::library;

	std::printf("ThumbnailKey\n");
	{
		const std::string a = ThumbnailKey("/scenes/cat.ply", 1000, 1700000000);
		Check(a.size() == 16, "16 hex digits");
		Check(a.find_first_not_of("0123456789abcdef") == std::string::npos, "lower-case hex");
		Check(a == ThumbnailKey("/scenes/cat.ply", 1000, 1700000000), "stable for the same file");
		Check(a != ThumbnailKey("/scenes/cat.ply", 1001, 1700000000), "a new size: a new key");
		Check(a != ThumbnailKey("/scenes/cat.ply", 1000, 1700000001), "a new modified time: a new key");
		Check(a != ThumbnailKey("/scenes/dog.ply", 1000, 1700000000), "another path: another key");
		Check(ThumbnailKey("a", 12, 0) != ThumbnailKey("a1", 2, 0), "path and size do not run together");
		Check(ThumbnailKey("content://x/document/1", 5, 6) != ThumbnailKey("content://x/document/1", 6, 5),
		      "size and time are not interchangeable");
		Check(ThumbnailFileName(a) == a + "_2x1.png", "file name is <key>_2x1.png (a view pair)");
	}

	std::printf("TrimThumbnailCache\n");
	{
		const fs::path dir = fs::temp_directory_path() / "gs_library_cache_test";
		std::error_code ec;
		fs::remove_all(dir, ec);
		fs::create_directories(dir);
		for (int i = 0; i < 12; ++i) {
			char name[32];
			std::snprintf(name, sizeof(name), "%02d_2x1.png", i);
			Touch(dir / name, 1000 - i * 10);  // 00 is the oldest
		}
		Touch(dir / "half.png.tmp", 0);
		Touch(dir / "notes.txt", 5000);
		Check(TrimThumbnailCache(dir.string(), 20) == 1, "under the limit: only the leftover .tmp goes");
		Check(CountPngs(dir) == 12, "under the limit: every picture stays");
		Check(TrimThumbnailCache(dir.string(), 8) == 4, "4 over the limit: 4 removed");
		Check(CountPngs(dir) == 8, "8 pictures left");
		Check(!fs::exists(dir / "00_2x1.png") && !fs::exists(dir / "03_2x1.png"), "the oldest went");
		Check(fs::exists(dir / "04_2x1.png") && fs::exists(dir / "11_2x1.png"), "the newest stayed");
		Check(fs::exists(dir / "notes.txt"), "files that are not pictures are left alone");
		Check(TrimThumbnailCache((dir / "missing").string(), 8) == 0, "a missing dir is fine");
		Check(TrimThumbnailCache("", 8) == 0, "no dir is fine");
		Check(kMaxThumbnails == 500, "the limit is 500");
		fs::remove_all(dir, ec);
	}

	std::printf("SanitizeDisplayName\n");
	{
		Check(SanitizeDisplayName("cat.ply") == "cat.ply", "a plain name is kept");
		Check(SanitizeDisplayName("My Scene (2).spz") == "My Scene (2).spz", "spaces and brackets are kept");
		Check(SanitizeDisplayName("../../etc/passwd") == "_.._etc_passwd", "no path can leave the dir");
		Check(SanitizeDisplayName("a/b\\c.ply") == "a_b_c.ply", "separators become _");
		Check(SanitizeDisplayName("..") == "file", "\"..\" is not a name");
		Check(SanitizeDisplayName(".") == "file", "\".\" is not a name");
		Check(SanitizeDisplayName("") == "file", "never empty");
		Check(SanitizeDisplayName(".hidden.ply") == "hidden.ply", "no hidden files");
		Check(SanitizeDisplayName("bad:*?\"<>|\x01name.sog") == "bad________name.sog", "reserved and control characters");
		Check(SanitizeDisplayName("caf\xc3\xa9.ply") == "caf\xc3\xa9.ply", "UTF-8 is kept whole");
		const std::string longName = std::string(300, 'x') + ".spz";
		const std::string s = SanitizeDisplayName(longName);
		Check(s.size() == 120 && s.compare(s.size() - 4, 4, ".spz") == 0, "at most 120 bytes, extension kept");
		std::string longUtf8;
		for (int i = 0; i < 100; ++i) longUtf8 += "\xc3\xa9";
		longUtf8 += ".ply";
		const std::string u = SanitizeDisplayName(longUtf8);
		Check(u.size() <= 120 && ((unsigned char)u[u.size() - 5] & 0xC0) != 0xC0,
		      "a cut never splits a UTF-8 character");
		for (const std::string &n : {std::string("a/../b"), std::string("/abs"), std::string("..\\..\\x")}) {
			const std::string r = SanitizeDisplayName(n);
			Check(r.find('/') == std::string::npos && r.find('\\') == std::string::npos && r != ".." && r != ".",
			      "\"" + n + "\" -> \"" + r + "\" stays in the dir");
		}
	}

	std::printf("PlanCopyEviction\n");
	{
		const int64_t GB = 1024ll * 1024 * 1024, MB = 1024ll * 1024;
		std::vector<CachedCopy> copies = {
		    {"/c/a.ply", 800 * MB, 3}, {"/c/b.ply", 700 * MB, 1}, {"/c/open.ply", 400 * MB, 0}, {"/c/d.ply", 50 * MB, 2}};
		// 1950 MB held, plenty free: 100 MB more fits under 2 GB.
		Check(PlanCopyEviction(copies, 90 * MB, 50 * GB, kMaxCopyBytes, kMinFreeBytes, "/c/open.ply").empty(),
		      "fits: nothing removed");
		// 300 MB more: over 2 GB, the oldest that is not open goes first (b, then d).
		auto plan = PlanCopyEviction(copies, 300 * MB, 50 * GB, kMaxCopyBytes, kMinFreeBytes, "/c/open.ply");
		Check(plan.size() == 1 && plan[0] == 1, "over the total: the oldest (b) goes");
		// Low disk: 1.2 GB free, 300 MB incoming -> 0.9 GB left; free 100 MB more: d is too small, b goes.
		plan = PlanCopyEviction(copies, 300 * MB, GB + 200 * MB, 100 * GB, kMinFreeBytes, "/c/open.ply");
		Check(plan.size() == 1 && plan[0] == 1, "low disk: the oldest goes until 1 GB stays free");
		// Never the open scene, even when nothing else is enough.
		plan = PlanCopyEviction(copies, 3 * GB, 10 * GB, kMaxCopyBytes, kMinFreeBytes, "/c/open.ply");
		bool hasOpen = false;
		for (size_t i : plan) hasOpen |= copies[i].path == "/c/open.ply";
		Check(!hasOpen && plan.size() == 3, "too big: every other copy, never the open one");
		Check(kMaxCopyBytes == 2 * GB && kMinFreeBytes == GB, "the limits are 2 GB and 1 GB free");
	}

	std::printf("%d / %d checks passed\n", g_checks - g_failures, g_checks);
	return g_failures == 0 ? 0 : 1;
}
