#pragma once

#include "assemble/Scene.h"
#include "pmx/PmxWriter.h"

#include <vector>

namespace cardbridge::exporter {

// The conservative secondary-motion layer for garments the game left rigid: an outfit garment part
// with no DynamicBone chain of its own (a jacket, a coat, a poncho - the game only chains skirts,
// capes and hair) gets one "sway" bone childed to the body bone that holds its upper half, and the
// lower part of the mesh gives up a ramped share of its skin weights to that bone. Skin-tight
// garments (bra, shorts, tights, bodysuits - lower half within 10 mm of the body surface) are not
// hanging cloth and get no chain. MikuMikuDance
// physics then acts on the sway bone through one anchor body, one dynamic body and one joint whose
// fold axis is pinned on the gravity side at exactly zero: the authored drape is the rest pose at
// every frame, gravity can never pull the garment away from it, and in motion the hem lags the body
// with a soft pendulum. Nothing is added to a part that already has a chain, and the rest pose (and
// so the viewer's 1:1 drape) is unchanged by construction.
//
// `meshBase` is Exporter's per scene-mesh first PMX vertex index (-1 for a mesh that was not
// exported): it maps a part's mesh vertices onto the PMX vertex list the weights are edited in.
void AddGarmentSway(const assemble::Scene& scene, pmx::Model& model, float scale, const std::vector<int>& meshBase);

} // namespace cardbridge::exporter
