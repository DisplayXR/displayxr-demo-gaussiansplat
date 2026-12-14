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

// ── extras.displayxr.views ──────────────────────────────────────────────────

const char* kViewCam =
    R"({"convention":"opencv","rig":"camera","rest":{"position":[0,0,0],"rotation":[0,0,0,1]},)"
    R"("intrinsics":{"fx":1000,"fy":1000,"width":2000,"height":1000},"stereo":{"baseline_m":0.05},)"
    R"("focus":{"point":[0,0,2]}})";

//! `extras.displayxr = {version:1, camera?, views}` added at the top level.
std::string WithViews(std::string s, bool camera, const std::string& views) {
    std::string ns = "\"version\":1";
    if (camera) ns += std::string(",\"camera\":") + kViewCam;
    ns += ",\"views\":" + views;
    return AddTopLevel(s, "\"extras\":{\"displayxr\":{" + ns + "}}");
}

const char* kViewsGood =
    R"([{"id":"home","name":"Courtyard","ref":"camera"},)"
    R"({"id":"door","name":"Doorway","convention":"opencv","rig":"display",)"
    R"("rest":{"position":[-0.4,0,0.5],"rotation":[0,0.131,0,0.991]},)"
    R"("focus":{"point":[-0.1,0.0,3.1]},"dxr":{"ipd_factor":0.8},"transition":"fade"},)"
    R"({"id":"tower","name":"Tower","convention":"opencv",)"
    R"("rest":{"position":[1,0,0]},"transition":"cut"}])";

// One of each fault, between good entries: a missing convention, a duplicate id, a
// second ref, an entry with no rest, a non-object, an empty name, a bad ref value.
const char* kViewsBad =
    R"([{"id":"a","name":"A","convention":"opencv","rest":{"position":[0,0,1]}},)"
    R"({"id":"b","name":"No convention","rest":{"position":[0,0,2]}},)"
    R"({"id":"a","name":"Duplicate","convention":"opencv","rest":{"position":[0,0,3]}},)"
    R"({"id":"home","name":"Home","ref":"camera"},)"
    R"({"id":"home2","name":"Second ref","ref":"camera"},)"
    R"({"id":"c","name":"No rest","convention":"opencv","rig":"display"},)"
    R"(42,)"
    R"({"id":"d","name":"","convention":"opencv","rest":{"position":[0,0,4]}},)"
    R"({"id":"e","name":"Bad ref","ref":"photo"},)"
    R"({"id":"f","name":"F","convention":"opencv","rig":"sideways","rest":{"position":[0,0,5]},)"
    R"("transition":"wipe"}])";

GsSceneCamera LoadCam(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base,
                      const char* tag, std::string (*edit)(std::string)) {
    std::vector<GsVertex> v;
    GsSceneCamera cam;
    CHECK(ParseSogFile(RewriteMeta(base, tag, edit), v, nullptr, &cam));
    CHECK(v.size() == 1500);  // a views list never costs the cloud
    return cam;
}

void TestViews(const std::vector<std::pair<std::string, std::vector<uint8_t>>>& base) {
    std::printf("[extras.displayxr.views]\n");

    // No list: nothing changes (and no list means no default view is invented).
    {
        GsSceneCamera c = LoadCam(base, "views_none", EditBothCameras);
        CHECK(c.present && c.views.empty());
    }

    // The good list: order kept, the ref is the default, entries are full blocks.
    {
        GsSceneCamera c = LoadCam(base, "views_good",
                                  [](std::string s) { return WithViews(s, true, kViewsGood); });
        CHECK(c.present && std::fabs(c.baselineM - 0.05f) < 1e-6f);  // camera untouched
        CHECK(c.views.size() == 3);
        if (c.views.size() == 3) {
            CHECK(c.views[0].id == "home" && c.views[0].name == "Courtyard");
            CHECK(c.views[0].isDefault && !c.views[0].implicitDefault);
            CHECK(c.views[0].transition == GsViewTransitionHint::Auto);
            const GsSceneViewpoint& d = c.views[1];
            CHECK(d.id == "door" && !d.isDefault && d.block.present);
            CHECK(d.block.hasRigHint && d.block.rigHint == GsRigKind::Display);
            CHECK(d.block.hasRest && std::fabs(d.block.restPosition[0] + 0.4f) < 1e-6f);
            CHECK(d.block.hasFocus && std::fabs(d.block.focusPoint[2] - 3.1f) < 1e-6f);
            CHECK(d.block.hasDxrIpd && std::fabs(d.block.dxrIpdFactor - 0.8f) < 1e-6f);
            CHECK(d.block.fx == 0.0f);        // no intrinsics: the viewer inherits them
            CHECK(!d.block.hasStereo);        // ... and the baseline
            CHECK(d.block.authored);          // a viewpoint is never a capture
            CHECK(d.transition == GsViewTransitionHint::Fade);
            const GsSceneViewpoint& t = c.views[2];
            CHECK(t.id == "tower" && !t.block.hasRigHint && !t.block.hasFocus);
            CHECK(t.transition == GsViewTransitionHint::Cut);
        }
    }

    // The malformed list: each bad entry goes alone, the rest load in order.
    {
        GsSceneCamera c = LoadCam(base, "views_bad",
                                  [](std::string s) { return WithViews(s, true, kViewsBad); });
        CHECK(c.views.size() == 3);
        if (c.views.size() == 3) {
            CHECK(c.views[0].id == "a" && c.views[0].name == "A");  // the FIRST "a"
            CHECK(std::fabs(c.views[0].block.restPosition[2] - 1.0f) < 1e-6f);
            CHECK(c.views[1].id == "home" && c.views[1].isDefault);  // the FIRST ref, in place
            CHECK(c.views[2].id == "f");
            CHECK(!c.views[2].block.hasRigHint);                      // a bad rig is ignored
            CHECK(c.views[2].transition == GsViewTransitionHint::Auto); // a bad transition too
        }
        int defaults = 0;
        for (const GsSceneViewpoint& v : c.views) defaults += v.isDefault ? 1 : 0;
        CHECK(defaults == 1);
    }

    // A ref with no camera block is dropped; the default view goes first,
    // supplied by the loader, and the file opens as it does today.
    {
        GsSceneCamera c = LoadCam(base, "views_nocam", [](std::string s) {
            return WithViews(s, false,
                             R"([{"id":"home","name":"Home","ref":"camera"},)"
                             R"({"id":"x","name":"X","convention":"opencv","rest":{"position":[0,0,1]}}])");
        });
        CHECK(!c.present);
        CHECK(c.views.size() == 2);
        if (c.views.size() == 2) {
            CHECK(c.views[0].isDefault && c.views[0].implicitDefault);
            CHECK(c.views[1].id == "x");
        }
    }

    // No ref at all, camera present: the default view is put first.
    {
        GsSceneCamera c = LoadCam(base, "views_noref", [](std::string s) {
            return WithViews(s, true,
                             R"([{"id":"x","name":"X","convention":"opencv","rest":{"position":[0,0,1]}}])");
        });
        CHECK(c.present && c.views.size() == 2);
        if (c.views.size() == 2) CHECK(c.views[0].implicitDefault && c.views[1].id == "x");
    }

    // A list where nothing survives is no list.
    {
        GsSceneCamera c = LoadCam(base, "views_empty", [](std::string s) {
            return WithViews(s, false, R"([{"id":"home","name":"Home","ref":"camera"},7])");
        });
        CHECK(!c.present && c.views.empty());
    }

    // Not an array: ignored.
    {
        GsSceneCamera c = LoadCam(base, "views_obj",
                                  [](std::string s) { return WithViews(s, true, R"({"id":"x"})"); });
        CHECK(c.present && c.views.empty());
    }

    // A v2 bundle: top-level `camera` and top-level `views` (the camera block's rule).
    {
        GsSceneCamera c = LoadCam(base, "views_top", [](std::string s) {
            return AddTopLevel(s, std::string("\"camera\":") + kViewCam + ",\"views\":" + kViewsGood);
        });
        CHECK(c.present && c.views.size() == 3);
        if (c.views.size() == 3) CHECK(c.views[0].id == "home" && c.views[0].isDefault);
    }
    // Both places: the namespace's list wins.
    {
        GsSceneCamera c = LoadCam(base, "views_both", [](std::string s) {
            s = WithViews(s, true, R"([{"id":"only","name":"Only","ref":"camera"},)"
                                   R"({"id":"n2","name":"N2","ref":"camera"}])");
            return AddTopLevel(s, std::string("\"views\":") + kViewsGood);
        });
        CHECK(c.views.size() == 1);  // the duplicate ref drops; the top-level list is not read
        if (c.views.size() == 1) CHECK(c.views[0].id == "only");
    }

    // A namespace version this build does not read hides the list with the rest.
    {
        GsSceneCamera c = LoadCam(base, "views_ns2", [](std::string s) {
            return AddTopLevel(s, std::string("\"extras\":{\"displayxr\":{\"version\":2,\"camera\":") +
                                      kViewCam + ",\"views\":" + kViewsGood + "}}");
        });
        CHECK(!c.present && c.views.empty());
    }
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
        TestViews(base);
    }

    if (g_failures) {
        std::fprintf(stderr, "gs_sog_loader_test: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gs_sog_loader_test: all passed\n");
    return 0;
}
