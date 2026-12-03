// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Unit test for the SOG loader (ParseSogFile): SOG version 3 decodes
 *         to the same cloud as version 2, the version gate, and where the
 *         camera block is read from. No GPU, no Vulkan calls. Exit 0 = pass.
 *
 * Fixtures (testdata/sog/): one synthetic 1500-gaussian degree-1 PLY
 * (make_synthetic_ply.py, seed 7) encoded twice —
 *   synthetic_v2.sog  by splat-transform 3.10.3 (the last release writing v2)
 *   synthetic_v3.sog  by splat-transform 3.13.1 (writes v3)
 * Both runs quantise the positions identically; rotations, opacity and the
 * codebooks differ only by each version's own quantisation error. So a v3
 * decode that matched v2 within those errors is a correct decode — reading a
 * v3 quaternion as v2's smallest-three, or a v3 opacity byte as linear, is off
 * by tens of degrees / tenths of opacity and fails loudly.
 *
 * The version-gate and camera-block cases rewrite the v3 bundle's meta.json
 * into a new STORED zip in the temp dir (the loader reads stored members).
 *
 * Usage: gs_sog_loader_test <testdata/sog dir>
 */

#include "gs_sog_loader.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

std::vector<uint8_t> ReadAll(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

// ── A minimal PKZip reader/writer, enough to rewrite one member ─────────────

uint16_t Le16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t Le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

//! All members of `zip`, inflated. Reads the central directory.
bool ReadZip(const std::vector<uint8_t>& zip,
             std::vector<std::pair<std::string, std::vector<uint8_t>>>& out) {
    if (zip.size() < 22) return false;
    size_t eocd = zip.size() - 22;
    while (eocd > 0 && Le32(&zip[eocd]) != 0x06054b50u) eocd--;
    if (Le32(&zip[eocd]) != 0x06054b50u) return false;
    const uint16_t entries = Le16(&zip[eocd + 10]);
    size_t cd = Le32(&zip[eocd + 16]);
    for (uint16_t e = 0; e < entries; e++) {
        if (cd + 46 > zip.size() || Le32(&zip[cd]) != 0x02014b50u) return false;
        const uint16_t method = Le16(&zip[cd + 10]);
        const uint32_t csize = Le32(&zip[cd + 20]);
        const uint32_t usize = Le32(&zip[cd + 24]);
        const uint16_t nlen = Le16(&zip[cd + 28]);
        const uint16_t xlen = Le16(&zip[cd + 30]);
        const uint16_t clen = Le16(&zip[cd + 32]);
        const uint32_t lho = Le32(&zip[cd + 42]);
        const std::string name((const char*)&zip[cd + 46], nlen);
        const size_t data = lho + 30 + Le16(&zip[lho + 26]) + Le16(&zip[lho + 28]);
        std::vector<uint8_t> bytes(usize);
        if (method == 0) {
            std::memcpy(bytes.data(), &zip[data], usize);
        } else if (method == 8) {
            z_stream zs{};
            if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) return false;
            zs.next_in = const_cast<Bytef*>(&zip[data]);
            zs.avail_in = csize;
            zs.next_out = bytes.data();
            zs.avail_out = usize;
            const int rc = inflate(&zs, Z_FINISH);
            inflateEnd(&zs);
            if (rc != Z_STREAM_END) return false;
        } else {
            return false;
        }
        out.emplace_back(name, std::move(bytes));
        cd += 46 + nlen + xlen + clen;
    }
    return true;
}

void Put16(std::vector<uint8_t>& v, uint16_t x) { v.push_back(x & 0xff); v.push_back(x >> 8); }
void Put32(std::vector<uint8_t>& v, uint32_t x) { Put16(v, x & 0xffff); Put16(v, x >> 16); }

//! A STORED zip of `members`.
std::vector<uint8_t> WriteZip(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& members) {
    std::vector<uint8_t> out, cd;
    for (const auto& [name, bytes] : members) {
        const uint32_t crc = (uint32_t)crc32(0L, bytes.data(), (uInt)bytes.size());
        const uint32_t off = (uint32_t)out.size();
        Put32(out, 0x04034b50u); Put16(out, 20); Put16(out, 0); Put16(out, 0);
        Put16(out, 0); Put16(out, 0); Put32(out, crc);
        Put32(out, (uint32_t)bytes.size()); Put32(out, (uint32_t)bytes.size());
        Put16(out, (uint16_t)name.size()); Put16(out, 0);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), bytes.begin(), bytes.end());

        Put32(cd, 0x02014b50u); Put16(cd, 20); Put16(cd, 20); Put16(cd, 0); Put16(cd, 0);
        Put16(cd, 0); Put16(cd, 0); Put32(cd, crc);
        Put32(cd, (uint32_t)bytes.size()); Put32(cd, (uint32_t)bytes.size());
        Put16(cd, (uint16_t)name.size()); Put16(cd, 0); Put16(cd, 0); Put16(cd, 0); Put16(cd, 0);
        Put32(cd, 0); Put32(cd, off);
        cd.insert(cd.end(), name.begin(), name.end());
    }
    const uint32_t cdOff = (uint32_t)out.size();
    out.insert(out.end(), cd.begin(), cd.end());
    Put32(out, 0x06054b50u); Put16(out, 0); Put16(out, 0);
    Put16(out, (uint16_t)members.size()); Put16(out, (uint16_t)members.size());
    Put32(out, (uint32_t)cd.size()); Put32(out, cdOff); Put16(out, 0);
    return out;
}

//! The v3 bundle with its meta.json passed through `edit` (string surgery on
//! the JSON text: the fixture's meta is splat-transform's, so its shape is
//! known), written to the temp dir. Returns the path.
std::string RewriteMeta(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base,
                        const std::string& tag, std::string (*edit)(std::string)) {
    auto members = base;
    for (auto& [name, bytes] : members) {
        if (name != "meta.json") continue;
        std::string meta(bytes.begin(), bytes.end());
        meta = edit(meta);
        bytes.assign(meta.begin(), meta.end());
    }
    const auto path = std::filesystem::temp_directory_path() / ("gs_sog_test_" + tag + ".sog");
    const auto zip = WriteZip(members);
    std::ofstream(path, std::ios::binary).write((const char*)zip.data(), (std::streamsize)zip.size());
    return path.string();
}

std::string ReplaceOnce(std::string s, const std::string& from, const std::string& to) {
    const size_t at = s.find(from);
    if (at != std::string::npos) s.replace(at, from.size(), to);
    return s;
}

//! Insert `fields` (",\"k\":v ...") right after the opening brace.
std::string AddTopLevel(std::string s, const std::string& fields) {
    const size_t at = s.find('{');
    return s.substr(0, at + 1) + fields + "," + s.substr(at + 1);
}

const char* kCamA = R"({"convention":"opencv","stereo":{"baseline_m":0.011}})";
const char* kCamB = R"({"convention":"opencv","stereo":{"baseline_m":0.022}})";

std::string EditV4(std::string s) { return ReplaceOnce(s, "\"version\":3", "\"version\":4"); }
std::string EditV1(std::string s) { return ReplaceOnce(s, "\"version\":3", "\"version\":1"); }
std::string EditTopCamera(std::string s) { return AddTopLevel(s, std::string("\"camera\":") + kCamA); }
std::string EditBothCameras(std::string s) {
    return AddTopLevel(s, std::string("\"camera\":") + kCamA +
                              ",\"extras\":{\"displayxr\":{\"version\":1,\"camera\":" + kCamB +
                              ",\"collision\":{\"kind\":\"none\"}}}");
}
std::string EditExtrasNullCamera(std::string s) {
    return AddTopLevel(s, std::string("\"camera\":") + kCamA +
                              ",\"extras\":{\"displayxr\":{\"version\":1,\"camera\":null}}");
}
std::string EditExtrasNsV2(std::string s) {
    return AddTopLevel(s, std::string("\"camera\":") + kCamA +
                              ",\"extras\":{\"displayxr\":{\"version\":2,\"camera\":" + kCamB + "}}");
}
std::string EditExtrasOnlyNoVersion(std::string s) {
    return AddTopLevel(s, std::string("\"extras\":{\"displayxr\":{\"camera\":") + kCamB + "}}");
}

//! Angle between two unit quaternions (w,x,y,z), sign-insensitive, degrees.
double QuatAngleDeg(const float* a, const float* b) {
    double d = 0.0;
    for (int i = 0; i < 4; i++) d += (double)a[i] * (double)b[i];
    d = std::min(1.0, std::fabs(d));
    return 2.0 * std::acos(d) * 180.0 / 3.14159265358979323846;
}

void TestV3MatchesV2(const std::string& dir) {
    std::printf("[v3 decodes to the v2 cloud]\n");
    std::vector<GsVertex> v2, v3;
    SogFileInfo i2, i3;
    CHECK(ParseSogFile(dir + "/synthetic_v2.sog", v2, &i2));
    CHECK(ParseSogFile(dir + "/synthetic_v3.sog", v3, &i3));
    CHECK(i2.version == 2);
    CHECK(i3.version == 3);
    CHECK(i2.shBands == 1 && i3.shBands == 1);
    CHECK(v2.size() == 1500 && v3.size() == 1500);
    if (v2.size() != v3.size() || v2.empty()) return;

    double maxPos = 0, maxAng = 0, sumAng = 0, maxOp = 0, maxScaleRel = 0, maxDc = 0;
    for (size_t i = 0; i < v2.size(); i++) {
        for (int k = 0; k < 3; k++)
            maxPos = std::max(maxPos, (double)std::fabs(v2[i].position[k] - v3[i].position[k]));
        const double ang = QuatAngleDeg(v2[i].rotation, v3[i].rotation);
        maxAng = std::max(maxAng, ang);
        sumAng += ang;
        maxOp = std::max(maxOp, (double)std::fabs(v2[i].scale_opacity[3] - v3[i].scale_opacity[3]));
        for (int k = 0; k < 3; k++) {
            const double a = v2[i].scale_opacity[k], b = v3[i].scale_opacity[k];
            maxScaleRel = std::max(maxScaleRel, std::fabs(a - b) / std::max(a, b));
            maxDc = std::max(maxDc, (double)std::fabs(v2[i].sh[k] - v3[i].sh[k]));
        }
    }
    const double meanAng = sumAng / (double)v2.size();
    std::printf("  max |dpos| %.2e  rot max %.2f deg mean %.2f deg  max |dopacity| %.4f  "
                "max scale rel %.3f  max |dDC| %.3f\n",
                maxPos, maxAng, meanAng, maxOp, maxScaleRel, maxDc);
    // Same mins/maxs, same 16-bit grid: positions agree to float precision.
    CHECK(maxPos < 1.0e-4);
    // v2 smallest-three <= ~2 deg, v3 exp map <= ~1.2 deg; their sum bounds it.
    CHECK(maxAng < 3.5);
    CHECK(meanAng < 1.5);
    // v2 linear step 1/255, v3 sqrt step <= 2*sqrt(A)/204; both well under 0.02.
    CHECK(maxOp < 0.02);
    // Codebooks are fitted per run, so allow each quantiser's own error.
    CHECK(maxScaleRel < 0.15);
    CHECK(maxDc < 0.15);
}

void TestVersionGate(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base) {
    std::printf("[version gate]\n");
    std::vector<GsVertex> v;
    SogFileInfo fi;
    CHECK(!ParseSogFile(RewriteMeta(base, "v4", EditV4), v, &fi));
    CHECK(fi.version == 4);
    CHECK(fi.error.find("unsupported SOG version 4") != std::string::npos);
    CHECK(!ParseSogFile(RewriteMeta(base, "v1", EditV1), v, &fi));
    CHECK(fi.version == 1);
    // The rewritten (stored) v3 zip itself still loads: the edits are the cause.
    CHECK(ParseSogFile(RewriteMeta(base, "v3", [](std::string s) { return s; }), v, &fi));
    CHECK(fi.version == 3 && v.size() == 1500);
}

float LoadBaseline(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base,
                   const char* tag, std::string (*edit)(std::string), bool* present) {
    std::vector<GsVertex> v;
    GsSceneCamera cam;
    const bool ok = ParseSogFile(RewriteMeta(base, tag, edit), v, nullptr, &cam);
    CHECK(ok);
    *present = cam.present;
    return cam.baselineM;
}

void TestCameraLocation(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base) {
    std::printf("[camera block location]\n");
    bool present = false;
    float b = 0.0f;

    b = LoadBaseline(base, "cam_none", [](std::string s) { return s; }, &present);
    CHECK(!present);

    b = LoadBaseline(base, "cam_top", EditTopCamera, &present);
    CHECK(present && std::fabs(b - 0.011f) < 1e-6f);

    // extras.displayxr.camera wins over the top level.
    b = LoadBaseline(base, "cam_both", EditBothCameras, &present);
    CHECK(present && std::fabs(b - 0.022f) < 1e-6f);

    // A null at the extras path falls through to the top level.
    b = LoadBaseline(base, "cam_null", EditExtrasNullCamera, &present);
    CHECK(present && std::fabs(b - 0.011f) < 1e-6f);

    // A namespace version this build does not know is not read at all.
    b = LoadBaseline(base, "cam_ns2", EditExtrasNsV2, &present);
    CHECK(present && std::fabs(b - 0.011f) < 1e-6f);

    // No namespace version reads as version 1.
    b = LoadBaseline(base, "cam_extras", EditExtrasOnlyNoVersion, &present);
    CHECK(present && std::fabs(b - 0.022f) < 1e-6f);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: gs_sog_loader_test <testdata/sog dir>\n");
        return 2;
    }
    const std::string dir = argv[1];

    TestV3MatchesV2(dir);

    std::vector<std::pair<std::string, std::vector<uint8_t>>> base;
    const bool zipOk = ReadZip(ReadAll(dir + "/synthetic_v3.sog"), base);
    CHECK(zipOk);
    if (zipOk) {
        TestVersionGate(base);
        TestCameraLocation(base);
    }

    if (g_failures) {
        std::fprintf(stderr, "gs_sog_loader_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_sog_loader_test: all passed\n");
    return 0;
}
