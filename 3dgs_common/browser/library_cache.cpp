// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
#include "library_cache.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <system_error>

namespace fs = std::filesystem;

namespace dxr::library {

namespace {

uint64_t Fnv1a(uint64_t h, const void *data, size_t n)
{
	const unsigned char *p = (const unsigned char *)data;
	for (size_t i = 0; i < n; ++i) {
		h ^= p[i];
		h *= 1099511628211ull;
	}
	return h;
}

bool EndsWith(const std::string &s, const char *tail)
{
	const size_t n = std::char_traits<char>::length(tail);
	return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
}

} // namespace

std::string
ThumbnailKey(const std::string &pathOrUri, int64_t size, int64_t mtime)
{
	uint64_t h = 1469598103934665603ull;
	h = Fnv1a(h, pathOrUri.data(), pathOrUri.size());
	const unsigned char sep = 0xff;  // never in a UTF-8 string: ("a", 12) and ("a1", 2) differ
	h = Fnv1a(h, &sep, 1);
	// Little-endian bytes, whatever the host, so the key is the same on every leg.
	unsigned char b[16];
	for (int i = 0; i < 8; ++i) b[i] = (unsigned char)(((uint64_t)size >> (8 * i)) & 0xff);
	for (int i = 0; i < 8; ++i) b[8 + i] = (unsigned char)(((uint64_t)mtime >> (8 * i)) & 0xff);
	h = Fnv1a(h, b, sizeof(b));
	char out[17];
	std::snprintf(out, sizeof(out), "%016llx", (unsigned long long)h);
	return out;
}

std::string
ThumbnailFileName(const std::string &key)
{
	return key + "_2x1.png";
}

size_t
TrimThumbnailCache(const std::string &dir, size_t maxFiles)
{
	if (dir.empty()) return 0;
	struct File {
		fs::path path;
		fs::file_time_type time;
	};
	std::vector<File> pngs;
	size_t removed = 0;
	std::error_code ec;
	fs::directory_iterator it(fs::path(dir), ec);
	const fs::directory_iterator end;
	for (; !ec && it != end; it.increment(ec)) {
		std::error_code fec;
		if (!it->is_regular_file(fec)) continue;
		const std::string name = it->path().filename().string();
		if (EndsWith(name, ".tmp")) {
			if (fs::remove(it->path(), fec)) ++removed;
			continue;
		}
		if (!EndsWith(name, ".png")) continue;
		const auto t = fs::last_write_time(it->path(), fec);
		pngs.push_back({it->path(), fec ? fs::file_time_type::min() : t});
	}
	if (pngs.size() <= maxFiles) return removed;
	std::sort(pngs.begin(), pngs.end(), [](const File &a, const File &b) {
		if (a.time != b.time) return a.time < b.time;
		return a.path.filename().string() < b.path.filename().string();
	});
	const size_t drop = pngs.size() - maxFiles;
	for (size_t i = 0; i < drop; ++i) {
		std::error_code rec;
		if (fs::remove(pngs[i].path, rec)) ++removed;
	}
	return removed;
}

std::string
SanitizeDisplayName(const std::string &displayName)
{
	std::string s;
	s.reserve(displayName.size());
	for (unsigned char c : displayName) {
		const bool ok = c >= 0x80 ||  // UTF-8 (a multibyte character, whole)
		                (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		                c == '.' || c == '_' || c == '-' || c == ' ' || c == '(' || c == ')' || c == '+' ||
		                c == ',';
		s.push_back(ok ? (char)c : '_');
	}
	// No leading dots or spaces (hidden files, "." and ".."), no trailing dots or spaces.
	size_t a = 0;
	while (a < s.size() && (s[a] == '.' || s[a] == ' ')) ++a;
	size_t b = s.size();
	while (b > a && (s[b - 1] == '.' || s[b - 1] == ' ')) --b;
	s = s.substr(a, b - a);
	// At most 120 bytes, the extension kept, never cutting a UTF-8 character in two.
	constexpr size_t kMax = 120;
	if (s.size() > kMax) {
		std::string ext;
		const size_t dot = s.rfind('.');
		if (dot != std::string::npos && s.size() - dot <= 16) ext = s.substr(dot);
		size_t keep = kMax - ext.size();
		while (keep > 0 && ((unsigned char)s[keep] & 0xC0) == 0x80) --keep;  // a continuation byte
		s = s.substr(0, keep) + ext;
	}
	if (s.empty() || s[0] == '.') s = "file" + s;
	return s;
}

std::vector<size_t>
PlanCopyEviction(const std::vector<CachedCopy> &copies, int64_t incomingBytes, int64_t freeBytes,
                 int64_t maxTotalBytes, int64_t minFreeBytes, const std::string &keepPath)
{
	int64_t total = incomingBytes;
	for (const CachedCopy &c : copies) total += c.bytes;
	int64_t freeAfter = freeBytes - incomingBytes;
	std::vector<size_t> order;
	for (size_t i = 0; i < copies.size(); ++i) {
		if (!keepPath.empty() && copies[i].path == keepPath) continue;
		order.push_back(i);
	}
	std::stable_sort(order.begin(), order.end(),
	                 [&](size_t a, size_t b) { return copies[a].lastUsed < copies[b].lastUsed; });
	std::vector<size_t> out;
	for (size_t i : order) {
		if (total <= maxTotalBytes && freeAfter >= minFreeBytes) break;
		out.push_back(i);
		total -= copies[i].bytes;
		freeAfter += copies[i].bytes;
	}
	return out;
}

} // namespace dxr::library
