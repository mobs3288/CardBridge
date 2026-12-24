#pragma once

#include "assemble/JiggleSettings.h"
#include "assemble/Scene.h"
#include "pmx/PmxWriter.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace cardbridge::exporter {

// Collision groups of the exported bodies. In the PMX a rigid body's mask has bit n set for every group it collides with (the
// Bullet filter; saba, babylon-mmd and MikuMikuDance itself take it as is), so colliders list only the chains and chains list only
// colliders. Chains are group 1. Colliders are group 0, or 2..13 when they overlap some chain body in the rest pose (see AddPhysics):
// a chain body's mask lists the collider groups it may meet. The body's own jiggle (skin, not a strand) meets only the generated arm
// colliders (group 15), never its own bust / hip hit spheres, or those would push it for ever and it would shiver at rest.
//
// Hair has its own collision channel: group 14 holds hair-fitted twins of the game's colliders, shrunk to the hair's rest clearance
// so a strand never starts in contact (see assemble/HairFit.h). Hair bodies meet group 14 and nothing else - never the oversized
// cloth colliders they start inside of. Garments and jiggle do not meet group 14, so their behaviour is unchanged.
constexpr uint8_t kPmxGroupChain = 1;
constexpr uint8_t kPmxGroupHairCollider = 14;

// Physics for the PMX: every DynamicBone chain of the scene (hair, skirts, ribbons; the body's own breast / hip jiggle chains when their switch is on) becomes one capsule body per
// chain bone, the root following its bone (kinematic) and the rest free, joined by 6-DOF spring joints at the bones' heads, and every body
// collider becomes a kinematic capsule or sphere the chains collide with. Positions are scaled by `scale` like the rest of the model.
// Outfit chains (skirts, capes, kimono panels, skirt hems) are never simulated: the skirt exports as the card's authored
// drape and only follows its bones. (Koikatsu garment physics was removed by the author's decision — see docs/GARMENT_PHYSICS.md.)
//
// The mapping from the game's parameters follows what the particle update does: damping becomes the bodies' damping rates (the same
// decay a second), elasticity the swing rate of each joint's spring (stiffness = inertia of everything below it * rate^2, never more than
// 15 rad/s for the one link it acts on), stiffness the rotation limits (at most 35 degrees a link) and the least spring that keeps a strand
// standing out sideways from drooping; gravity and force are not carried (the PMX world has its own gravity, 9.8 m/s^2 is assumed for
// the spring). The body's own jiggle is built as a physical mass-spring-damper mapping of assemble::JiggleSettings: mode-2
// bodies whose mass follows the setting and tapers toward the tip, damping derived from the damper (1 - exp(-c / 2m)), and a
// three-axis joint whose limits follow the amplitudes (X the forward / back flop, Z the sideways sway, Y a small twist), with
// springs derived from the same stiffness and mass as the preview. This keeps what the viewer simulates and what
// MikuMikuDance plays from the same numbers. The two sides of a bust / hip pair are additionally tied together by one soft
// coordination 6-DOF joint per corresponding rotating link (a share of the link's hold spring on the relative rotation plus a
// hard envelope at 75% of the link's own), so the pair reads as one connected structure with independently deformable sides
// instead of two independent objects; common motion costs nothing (both bodies turning together keeps the relative rotation at zero).
// `bustOverride`, when given, is used ONLY by the character's own breast chains (jiggleBust && bust); the hip chains,
// hair, garments, colliders and every other rigid body/joint keep the ordinary `jiggle` settings. With the default
// nullptr the function follows exactly the same path as before this parameter existed - no extra bodies, joints or
// changed numbers anywhere. Garment-aware exports pass the derived supported-breast profile here; the profile itself
// is a copy (see assemble/BraPhysicsProfile.h), never a mutation of `jiggle`.
void AddPhysics(const assemble::Scene& scene, pmx::Model& model, float scale, bool jiggleBust = true, bool jiggleButt = true,
                const assemble::JiggleSettings& jiggle = {}, const assemble::JiggleSettings* bustOverride = nullptr);

// Garment chains — skirts, capes, kimono panels, skirt hems — may follow the thighs through an append bone (MikuMikuDance's 付与).
// The append rate is deliberately kept at the v0.2.1-alpha release value (kLegFollow = 0.75f), which the author approved of.
void AddLegFollow(const assemble::Scene& scene, pmx::Model& model);

// Applies MMD's 付与 leg-follow to one hanging garment bone (the rule AddLegFollow applies to a garment chain's root):
// the bone follows the thigh it hangs over, by how far in front of it and between the legs it sits. `rootPos` is the
// bone's position and `lowestY` the garment's lowest point, both in scene units. Returns true when the bone was made
// to follow a thigh.
bool ApplyLegFollowToBone(const assemble::Scene& scene, pmx::Model& model, int bone, Vec3 rootPos, float lowestY);

// The bones of a chain that get a rigid body: the chain's valid bones without its stubs. A stub is a leaf node that points back up the chain
// (the skirts' cf_j_sk_xx_05_end sits above its parent): a body spanning to it would stand on its joint upside down and flip over in
// MikuMikuDance, so the parent stays the last link and its body carries on in the direction the chain came from.
std::vector<int> PhysicsChainBones(const assemble::Scene& scene, const assemble::SceneChain& chain);

// Face expressions: one vertex morph per scene expression (brow / eye / mouth pattern, closed or open, relative to the resting
// expression built into the vertices) and one per raw blend shape. `meshBase[i]` is the PMX index of scene mesh i's first vertex,
// -1 for a mesh that was not exported. Returns the number of morphs added. `shapes`, when given, gets each expression morph's name mapped to
// the game pattern it plays (SceneExpression::shape, "a_l_op"), what AddMmdMorphs builds the standard morphs from.
size_t AddExpressionMorphs(const assemble::Scene& scene, pmx::Model& model, const std::vector<int>& meshBase, float scale,
                           std::map<std::string, std::string>* shapes = nullptr);

// The least distance between the segments a-b and c-d (a segment may be a point).
float SegmentDistance(Vec3 a, Vec3 b, Vec3 c, Vec3 d);

// Euler angles (radians, x y z) of the rotation that turns +Y onto `axis`, in the order PMX rigid bodies use (yaw, then pitch, then roll).
Vec3 PmxRotationFromYAxis(Vec3 axis);

} // namespace cardbridge::exporter
