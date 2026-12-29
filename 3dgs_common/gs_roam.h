// Copyright 2026, The DisplayXR Project and its contributors
// SPDX-License-Identifier: Apache-2.0
/*!
 * @file
 * @brief  Roaming: standing inside a scene and walking through it.
 *
 * A site scan can be looked at from outside, like a model (the display rig), or from
 * inside, like a place (the camera rig). This is the second. No capture camera is
 * needed: the floor and the walls come from the splats themselves, as a voxel grid
 * built once at load, and so does the spot to start from.
 *
 * The scene's unit is unknown, so every length is in EYE HEIGHTS, and the eye height is
 * a share of the main object's size (kGsRoamEyeShare). The user can change it.
 *
 * Depth: the display's plane follows what is in front (GsRoamer::convergence), and the
 * eye spread is what brings a background at infinity to the comfort limit of
 * gs_comfort.h. Head movement scales with it, so depth and look-around stay in
 * proportion, as on the display rig.
 *
 * App space throughout: +y up, looking down -z at yaw 0.
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

struct GsVertex;
struct GsFitBounds;
struct GsSceneCamera;
struct GsSceneMeasurements;

constexpr float kGsRoamEyeM = 1.6f;           //!< a standing eye, metres
//! No splat file says how large its units are. Scans of places are mostly in metres; a main
//! object this wide is taken for one. Below it the eye height is a share of the object's size.
constexpr float kGsRoamMetricSize = 15.0f;
constexpr float kGsRoamEyeShare = 0.025f;
//! A smaller scene is a home in metres when this much of it has a ceiling at the height of one.
constexpr float kGsRoamIndoorShare = 0.35f;
//! The main object stands on a ground when this much of the way around it has one.
constexpr float kGsRoamGroundShare = 0.2f;
//! Voxels per eye height: fine enough for a doorway where the memory allows, else coarser.
constexpr float kGsRoamVoxelsPerEye = 8.0f;
constexpr float kGsRoamFineVoxelsPerEye = 20.0f;
constexpr float kGsRoamMaxVoxels = 128.0e6f;  //!< a byte each while building, a bit after
constexpr float kGsRoamVFovDeg = 50.0f;
constexpr float kGsRoamSpeed = 2.0f;          //!< eye heights per second

//! What is solid, from the splats.
class GsWalkGrid {
public:
    //! Built once, at load (the CPU copy of the cloud is freed after). Empty when the
    //! scene has no usable size.
    //! `eyeHeight` in scene units; 0 = by the rule above.
    static GsWalkGrid Build(const std::vector<GsVertex>& vertices, const GsFitBounds& bounds, float eyeHeight = 0.0f);

    bool  Valid() const { return !bits_.empty(); }
    float Resolution() const { return res_; }
    float EyeHeight() const { return eye_; }
    size_t Bytes() const { return bits_.size() * sizeof(uint64_t); }
    bool  Solid(float x, float y, float z) const;
    //! The top of the first solid at or below `fromY`, within `reach`.
    bool  FloorBelow(float x, float fromY, float z, float reach, float& outY) const;
    //! Distance along a unit direction to the first solid, or `reach`.
    float Ray(const float from[3], const float dir[3], float reach) const;

    struct Spot {
        bool  valid = false;
        float eye[3] = {0, 0, 0};
        float yaw = 0.0f;
        float enclosure = 0.0f;  //!< share of the horizon with something standing on it
        float area = 0.0f;       //!< connected walkable ground, square eye heights
    };
    //! The place to stand: on the largest connected ground, in the open, with the most around it.
    Spot  FindSpot() const;
    //! Rooms: less ground and less distance to the walls will do.
    void  SetIndoor(bool indoor) { indoor_ = indoor; }
    //! Share of the main object's columns with a free height between two surfaces of a room
    //! in metres: 2 to 4.5 units.
    float CeilingShare() const;
    //! Share of the way around the main object, just outside it, with a surface in the
    //! lower half of its height. 0 for a scan that ends at the object, also a closed one
    //! whose inside passes for a room, and where the grid does not reach around it.
    float GroundAround() const;
    //! The place of a camera that stands in the scene: free, with ground a few steps below it.
    //! `forward`: where it looks. Not valid when it hangs above the scene or outside it.
    Spot  SpotAt(const float eye[3], const float forward[3]) const;
    //! The same space in cells `by` times larger, solid where any of the small ones is.
    GsWalkGrid Coarser(int by) const;

private:
    bool At(int x, int y, int z) const {
        if (x < 0 || y < 0 || z < 0 || x >= n_[0] || y >= n_[1] || z >= n_[2]) return false;
        const size_t i = ((size_t)z * (size_t)n_[1] + (size_t)y) * (size_t)n_[0] + (size_t)x;
        return (bits_[i >> 6] >> (i & 63)) & 1u;
    }
    float min_[3] = {0, 0, 0};
    float object_[2] = {0, 0};  //!< the main object, x and z
    float objectHalf_[2] = {0, 0};
    float objectY_[2] = {0, 0};  //!< its bottom and its middle
    bool  indoor_ = false;
    int   n_[3] = {0, 0, 0};
    float res_ = 0.0f, eye_ = 0.0f;
    std::vector<uint64_t> bits_;
};

//! What a load keeps for roaming.
struct GsWalkScene {
    GsWalkGrid grid;
    GsWalkGrid::Spot spot;
};
//! Null when the scene is a photo (its camera already stands in it) or has no place to
//! stand. Called at load by both renderers, while the cloud is still in hand.
std::shared_ptr<const GsWalkScene> GsMeasureWalk(const std::vector<GsVertex>& vertices,
                                                 const GsSceneCamera& camera,
                                                 const GsSceneMeasurements& measurements);

//! A place, not an object: its file says so (a camera block of `kind: "authored"`), or the
//! main object stands on a ground that goes on around it. The display rig's orbit then
//! stops level with the pivot (gsorbit::OrbitPitchRange). `camera`: the scene's own block,
//! not a stored view's.
bool GsSceneHasGround(const GsSceneCamera& camera, const GsSceneMeasurements& measurements);

struct GsRoamInput {
    float forward = 0.0f, right = 0.0f, up = 0.0f;  //!< -1..1
    bool  fast = false;
    float yaw = 0.0f, pitch = 0.0f;                 //!< where the user looks, radians
};

//! The rig for one frame, for a camera rig with metersToVirtual 1.
struct GsRoamRig {
    float position[3];
    float rotation[4];           //!< xyzw
    float convergence;           //!< distance of the display's plane, scene units
    float eyeScale;              //!< scene units per metre of eye movement: ipd and parallax factor
    float verticalFov;           //!< radians
};

//! The walker. One per window; Enter() starts it on a scene.
class GsRoamer {
public:
    void Enter(const GsWalkGrid& grid, const GsWalkGrid::Spot& spot);
    //! One frame. `displayHeightM` and `nominalDistanceM` come from the display info.
    void Step(const GsWalkGrid& grid, const GsRoamInput& in, float dt);
    GsRoamRig Rig(float displayHeightM, float nominalDistanceM) const;
    //! A click: walk to what is seen at this place of the window (-1..1, y up; `aspect` =
    //! width / height). False when nothing is there.
    bool  WalkTo(const GsWalkGrid& grid, float x, float y, float aspect, bool fast);
    //! Before Step(): steers `in` towards the clicked place, yaw as well. Ends there, at an
    //! obstacle, or as soon as the user moves or looks by themselves.
    void  Follow(const GsWalkGrid& grid, GsRoamInput& in, float dt);
    bool  Following() const { return going_; }
    float LookYaw() const { return yaw_; }
    //! The user's size, 1 at Enter: twice as tall sees the place at half its size.
    void  Grow(float factor);
    float Size() const { return size_; }
    const float* Eye() const { return eye_; }
    //! Distance of the display's plane, scene units: always 2 m at the walker's scale.
    float Convergence() const;

private:
    bool  Blocked(const GsWalkGrid& g, float x, float feetY, float z) const;
    //! The ground around the feet rises steeper than a walker climbs; `up`: the unit
    //! direction it rises in, x and z.
    bool  Steep(const GsWalkGrid& g, float up[2]) const;
    float NearDepth(const GsWalkGrid& g) const;
    //! The ground under the body, averaged. False when there is too little of it.
    bool  Ground(const GsWalkGrid& g, float& outY) const;
    float eye_[3] = {0, 0, 0};
    float vel_[2] = {0, 0};
    float lift_ = 0.0f;          //!< raised above standing height by the user
    float ground_ = 0.0f;
    float fall_ = 0.0f;          //!< speed of a fall, scene units a second
    float yaw_ = 0.0f, pitch_ = 0.0f;
    float near_ = 1.0f;          //!< the nearest thing in view, smoothed
    float metre_ = 1.0f;         //!< a metre in scene units, for a walker of size 1
    float size_ = 1.0f;
    bool  going_ = false, goFast_ = false;
    float goal_[2] = {0, 0};     //!< x and z
    float turn_ = 0.0f;          //!< radians a second
    float still_ = 0.0f;         //!< seconds without getting closer
    float left_ = 0.0f;          //!< distance to the goal a frame ago
};
