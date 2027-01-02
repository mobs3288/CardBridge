# Garment physics for the PMX export — authored drape, stability, and secondary motion

**Status:** the physics described below is the design log for the export's hair/jiggle/sway layers. Update 16 adds the
body-proximity gate for synthesized sway; Update 15 is the authored-garment cloth behaviour (smooth world-gravity drape and
settling for authored garment DynamicBone chains in the viewer preview and the PMX).

## Update 16 — synthesized sway skips skin-tight garments (bra, shorts, tights)

The Update 13 synthesized sway chain is for hanging cloth, but a tight bra or pair of shorts has no authored
DynamicBone chain either and is tall and torso-skinned enough to pass the old filters. It then got three `sway`
bones and up to 45% of its lower-half weights: rest pose unchanged (so the static preview looked fine), but in
motion or MMD physics the pendulum swung the hem away from the torso and the body pushed through the garment
(on `KK_402712` + `KKCLOTHING_000606`, 465/2095 bra verts at up to 0.45 sway weight, 6.9 mm hem travel at a gentle
2.9°/link, 20.5 mm at 8.6°/link, against a 0.4 mm bra-to-skin gap).

`AddGarmentSway` now builds a grid of the body skin vertices (`body` and the hidden `body.under.*` pieces) and
skips a candidate whose lower half is skin-tight: at least half of its lower vertices within `kBodyHugDistance`
(10 mm) of the body surface. The bra (1635/1635) and shorts (496/496) are skipped; loose hanging cloth is kept
(the cape `outfit4.top` has 30 mm median clearance and keeps its chain). The rule uses only geometry and the body
surface, never a slot, part name or item id, and a scene with no body reference keeps the old behaviour.
Rest geometry, authored chains, hair and jiggle physics are unchanged.

## Update 15 — cloth curves from the shoulder and settles (no rigid upper arch, no shake)

Follow-up to Update 14 on the same modded coat: the raised-arm sleeves drooped, but the upper part near the shoulder/arm stayed a
stiff arch before the droop, and the physics visibly oscillated instead of settling. Two separate defects in the cloth step:

- **Stiff top / kinked arch (`src/assemble/PhysicsSim.cpp`, `src/assemble/Scene.h`)** — the bend clamp was a chord test around
  `restPos`, applied before the rod-length projection; restoring the link length then pushed the link back out of the clamp, so the
  bend limit was not actually honoured (Kafka `joint40`: root bent 28°, next link 65° against a 47° limit). The bend was concentrated
  into one kink, while the root cone itself was centred on the still-arm-rotated rest direction, so a ±47° cone could never let the
  first links leave a raised arm. Cloth now uses a wider stiffness envelope `GarmentClothBendRad = min(2.7 rad, 3.4 * 2 asin(1 - s))`
  (Kafka stiffness 0.6 -> 154.7° per link; a stiff 0.95 card still only gets 19.5°), the bend stop rotates the link direction (rod
  length preserved) and is solved with the rod and colliders in repeated passes, and the bend spring scales with stiffness
  (`GarmentClothSpringScale`, normalised at 0.6) so loose cloth folds freely while a stiff card keeps its authored shape.
- **Shaking / never settling (`src/assemble/PhysicsSim.cpp`, `src/export/PmxPhysics.cpp`)** — every constraint projection moved
  `pos` without adjusting `prev`/velocity, so the next step saw the correction as velocity: gravity re-pushed, the stop/collider/rod
  pushed back, and the chain kept swinging and chattering around its rest instead of damping out. Cloth constraint passes now remove
  the relative velocity into the rod (radial), the bend stop (outward component) and colliders (normal component, inelastic), like
  the jiggle solver already did. Gravity-driven cloth also gets a firmer velocity decay (`GarmentClothDamping`, 1.6x the card's damper;
  Kafka 0.15 -> 0.24) so it falls in one smooth arc without a pendulum rebound; the preview's rest threshold is 2.5e-5 m/step (1.5 mm/s)
  so a micrometre-scale contact settle sleeps instead of ticking forever. The PMX uses the same shared functions: cloth joints get the
  wide envelope (±154.7° X/Z, ±15.5° Y for Kafka), the stiffness-scaled spring rate (normalised so stiffness 0.6 keeps the card's
  omega) and the firmer damping (already at Bullet's 0.9999 cap for Kafka), no frozen joint.
  Hair, jiggle, synthesized auto-cloth chains and the static preview are untouched (auto cloth ON = OFF at rest bit-identical).

Verified: viewer live preview on Kafka (raised-arm pose) now bends smoothly from the shoulder along the whole sleeve, hangs nearly
straight under the shoulder, and reaches an identical frame within ~1.5 s with zero pixel difference after; default Kafka and Mosin
live physics settle to identical frames with no clipping; offline PMX reference (`tests/SpringRef.h` kinematic rotation) makes a
raised cloth chain fold in a spread arc and come to rest, and Kafka/Mosin PMX chains settle with 0 locked joints; static previews are
bit-identical to before and auto cloth ON/OFF previews match; unit (21201 checks) + format (100 checks) suites pass.

## Update 14 — authored garment cloth hangs under gravity again (sleeves droop like cloth)

The user's report on a modded coat (raised arm, long dark sleeve sticking out rigidly): the authored DynamicBone chains were present and
animated in the viewer, but did not hang. Root causes found in both paths:

- **Viewer preview (`src/assemble/PhysicsSim.cpp`)** — Koikatsu garment components carry `m_Gravity = (0,0,0)`; the classic chain step
  therefore had zero net force and the rest spring pulled every particle back to its arm-following rest pose. Each particle's envelope
  was also relative to the bone's posed orientation, so a chain could not fold cumulatively like a rope. Authored garment chains are now
  `cloth`: they get full world gravity (9.81 m/s² in the fixed 60 Hz step, same as MMD's world gravity), a softer shape spring
  (`kGarmentClothSpringScale` — the component's elasticity is zero-gravity shape memory and otherwise cancels gravity), and
  joint-relative rest (each link's rest direction turns with the simulated parent link, limit `GarmentClothBendRad(stiffness)`).
  Hair chains and synthesized auto-cloth chains are unchanged (auto cloth at rest stays 1:1 with auto cloth off).
- **Viewer `PhysicsTick` (`viewer/Pose.inc`)** — the first tick after switching physics on could be shorter than the 1/60 s fixed step,
  step nothing, report "not moving" and stop the preview before it started. A kick now advances at least one fixed step.
- **PMX export (`src/export/PmxPhysics.cpp`)** — garment joints were sized to hold a tiny droop and then dropped to a zero range by the
  "gravity beats the spring" lock, so every sleeve/coat joint was exported locked (rigid) in MikuMikuDance. Authored cloth chains now
  get the shared bend envelope `GarmentClothBendRad(stiffness)` (Kafka coat: ±47.2° instead of locked / 34.4°), no gravity-hold spring
  boost, and are never locked; limb colliders a cloth body starts buried in are excluded from its collision mask (so MMD does not
  eject a sleeve chain out of the arm it clothes). Hair, jiggle and auto-cloth chains keep their rules.

Verified: Kafka viewer with the raised-arm pose (sleeve hangs down from the raised arm after physics is switched on; static rest
preview bit-identical to before); Kafka PMX has 0 locked joints (was 26) and the cloth chains droop in the offline planar spring
reference; Mosin coat still settles cleanly with its static preview bit-identical; unit + format suites pass.

## Update 13 — conservative sway for garments the game left rigid

`src/export/GarmentSway.cpp` (the "Conservative sway" option chosen by the author, since grown into
a short chain): every exported outfit garment part with NO DynamicBone chain of its own (the game only
chains skirts, capes and hair, so jackets, coats and ponchos were rigid) gets a three-link `sway`
chain childed to the torso bone holding its upper half, starting at the sway line (55% of the part's
own height). Hem vertices below that line give up a ramped share of their skin weights (`kSwayMix`
0.45 at the very bottom, zero at the line) to the link whose band they fall in, never from limb bones
(the alias registry decides what is a limb, so sleeves stay with the arms and a chest-anchored chain
never pulls a wrist). Physics: one kinematic anchor body on the torso bone at the sway line, one
dynamic capsule per link, one 6-DOF spring joint per link with translation rigid, the fold axis a
one-sided zero stop on the gravity side (the authored drape is the rest pose at every frame), the
twist axis tight, the third axis symmetric, and a soft hold spring with a small floor so a short link
is not a free pendulum.
Nothing is added to a part that already has a chain, and the rest pose is unchanged by construction (the
sway bones sit at the same place as their parent until physics moves them). The viewer shows the plain drape;
the motion is MMD-side, like every other chain.
The chain root also takes MMD's 付与 leg-follow from the same shared rule as a skirt chain root
(`PmxPhysics::ApplyLegFollowToBone`, using the geometry `AddLegFollow` uses): a long coat's hem is
carried by the thigh it hangs over instead of the leg passing through it, and a short top gets none
because it does not hang over the legs.

## Update 12 — secondary-motion sway bones: physics that follows the skirt bone, not gravity

`(67)` implements the author's request — "preserve this (the exact viewer drape) and just apply the physics to it…
not a full drape like a curtain… its pull to the gravity understand?" The export keeps the base skirt chain untouched (no physics bodies or
joints on the skirt bones themselves, as decided in Update 11) and adds a separate **sway layer** on top:

- Every outfit DynamicBone chain (skirts, capes, kimono panels — never the body's jiggle, never hair) gets one
  `<bone> sway` bone per chain bone, childed at the same rest position, flagged rotatable/translatable but not visible.
- Every vertex skinned to a skirt bone gives up `kGarmentSwayMix` (0.28) of its share to the matching sway bone.
- The whole sway chain is one soft pendulum from a kinematic anchor on the skirt root bone: translation zero-range at the anchor joint, rotation enveloped like every link — so the ENTIRE panel lags the hip with delay and swings as one piece, like a real skirt, not just the hem.
- Physics acts on the sway layer only: the anchor body is kinematic (mode 0, group 1, empty mask), every link is a light dynamic body (mode 1, mass 0.10, damping 0.85) and every link, the root included, is free to rotate within its fold envelope.
- Each link joint pins its fold axis on the **gravity side at exactly zero** (opening only on the outward kick side,
  `kGarmentSwayFlex` = 0.32 rad, twist 0.14), so the wide authored flare is the pose at every frame: it cannot droop,
  cannot sag to gravity, cannot open into the curtain fold, and in motion only kicks outward and sloshes.
- The hold spring is sized from the card's own elasticity (`omega = 60·sqrt(elasticity)`, capped at a deliberately soft 5 rad/s)
  — a soft spring is what makes cloth slosh instead of snapping back; the gravity side of the fold axis stays pinned at zero regardless.

Frame 0 and the deep hip-motion frames (570/750) are 1:1 with the viewer; the physics is present and alive but can never
unmake the authored shape. If the flutter reads as too subtle or too strong, the knobs are `kGarmentSwayMix`,
`kGarmentSwayFlex` in `src/export/GarmentSway.cpp`, and `kGarmentSwayOmegaCap`.

## Update 11 — garment physics is deleted from the export

After repeated live review in MikuMikuDance (back panel vibrating/opening and clipping, the drape never matching the viewer), the author
ordered the garment physics removed outright:

- Outfit DynamicBone chains (skirts, capes, kimono panels, skirt hems — anything whose part starts with `outfit` and is not the body's
  own jiggle and not a hair chain) add **no rigid bodies and no joints** to the exported PMX. The mesh is skinned to the authored bones;
  nothing simulates on it; the skirt is the card's own drape at every frame, exactly like the viewer (the `(63)` behaviour), while hair,
  accessories and the bust/butt jiggle keep their physics unchanged.
- Removed with it: `kGarmentMassScale/-Cap/-MinDamping/-MaxDamping/-Twist/-Swing`, the garment branches of the envelope/spring/joint builders,
  the garment group/mask machinery in the collider pass (per-chain collision groups) and the `AddLegFollow` append-bone pass.
  Colliders meet group 1, limbs meet group 1 + the jiggle, general (non-outfit, non-hair) chains are unchanged. Group 14 is no longer
  an unused overflow slot: it is the reserved channel of the hair-fitted collider twins. Hair meets only group 14 (see
  `docs/HAIR_PMX_PHYSICS.md`); it no longer meets nothing, nor the cloth-sized colliders it starts inside of.
- The exported PMX matches the viewer 1:1 at every frame now, with zero physics invention; any "alive" motion has to come from a new
  mechanism, not from the deleted code.

## Update 10 — physics that follows the bones, not gravity (`(65)`)

The author's direction: the skirt must hold the authored shape at all times and feel alive —
"the shape is the same but it has physics while maintaining the shape." In MikuMikuDance the only
ways to do that are (a) kinematic bodies (physics off — that is `(63)`, the static build) or (b) dynamic bodies
bound to the skeleton with a near-zero swing budget. `(65)` is (b): bone-aligned (mode 2) bodies, the one-sided stop
welding the hang axis to the bind angle, and the per-link swing envelope cut from 0.10
(`kGarmentSwing`) to **0.05 rad** (~3°) on every swing axis. The spring stays the card's own
(`omega = 60·sqrt(elasticity)`), damping heavy (kGarmentMinDamping 0.85 — no ring). The panel can no longer be
pulled open by gravity or by a thigh except by the smallest angular amount; the silhouette is invariant.
The price, stated plainly: MikuMikuDance has no "skinned cloth tracked to the outline with real dynamics" mode — the
small sway you might notice IS the physics. If it feels identical to `(63)`, that is because it nearly is: the only
visible motion the physics can produce without moving the silhouette is this small. There is no third option in PMX
short of adding a dedicated secondary-motion bone layer.

## Update 9 — the drape is welded at rest, swaying only gently in motion

`(64)` is the build the author asked for: the skirt at rest is the exact bind-pose silhouette (the one-sided stop welds the
panel there), and the DynamicBone data follows the card's physics with a small deliberate swing budget per link
(`kGarmentSwing` = 0.10 rad per link on every axis) - enough for the skirt to breathe with the body, never enough to open
into the curtain shape that showed the undies in deep hip-motion frames. The hang axis remains pinned at zero (option A).
The rest pose is per-link pinned; during motion it sways gently.

## Update 8 — the garment physics is the card's own, verbatim

The export no longer caps the cloth's envelope or forces its centring spring to zero. Everything from the card's
DynamicBone components is now carried through unmodified:

- **Envelope**: the card's own stiffness drives the joint limits, uncapped — `2·asin(1 - stiffness)` per link (this
  card's stiffness 0.6 gives ~47° of fold per link). No cap of ours on the swing budget; the card authors the cloth.
- **Spring**: `omega = 60·sqrt(elasticity)` rad/s (this card's elasticity 0.1 → ~19 rad/s), expressed exactly as a Koikatsu
  DynamicBone pulls a particle back, with no flat 50 reference-spring of ours anywhere in the garment joints.
- **Unchanged from earlier updates**: the bind pose is the inter-load rest pose (the one-sided stop on the hang axis caps
  gravity — option A of the author's decision), the hip/thigh collider collision, and the leg-follow append remain.
  The viewer at frame 0 remains 1:1 with the export, and in deep hip motions the card's own physics decides how open the
  panels get.

## Update 5 — the skirt collides with the legs, and can fold out of their path

Two defects left the exported skirt unable to follow a leg:

1. **No cloth-vs-leg collision at all.** The contact-level exclusion dropped every skirt body that starts touching a collider
   (any drape authored to rest on the thighs is dropped), so the thigh passed straight through the front and side panels. The
   exclusion now applies only to bodies *buried deeper* than a rest allowance (`kRestContactAllow` = 0.12 model units, in step
   with the test suite's `kRestContactAllow`), so a panel resting on a hit sphere keeps its collision. Garment-vs-garment and
   hair stays at the contact level, and the rest allowance is in Model units; see `src/export/PmxPhysics.cpp`.
2. **A 23-degree flat swing budget.** The flat `kGarmentMaxBend` (0.40 rad) per link could not fold a panel out of a swinging
   thigh's path. The swing budget now **decreases from the hip yoke to the hem** (1.15 / 0.93 / 0.71 / 0.49 / 0.40 rad, like the
   reference cloth models' per-ring envelope); the twist axis stays nearly rigid (`kGarmentTwist`, ±0.15 rad); the hang side is
   still a zero stop at the authored angle, so the rest drape in the PMX is exactly the drape the viewer shows — only the motion
   budget changed, never the rest pose.

Measured in the offline replica (`tools/_mmdsim.cpp`, rebuilt against bullet, mode-2 bodies held to the bone): at rest every
skirt chain sits at the authored pose with 0.000 displacement; the exported masks include every hip/thigh collider group the
card ships; MikuMikuDance is the visual acceptance test, with the model already loaded for the user's leg-spread check.

## Update 4 — the garment hang side is a zero stop

The PMX's garment joints used to allow a small asymmetric droop on their hang side (`pin` = 0.04 + 0.22·(1 − stiffness)
rad, clamped to 4–13°). In a mode-2 (bone-aligned) chain nothing but that joint stop stands between a panel and MMD's
gravity, so whatever range the stop allows becomes droop. The hang side is now **zero range**: gravity cannot rotate a
panel out of its authored orientation, so the rest drape in the PMX is exactly the drape the viewer shows. The other
axes are untouched — the swing axis keeps the full `kGarmentMaxBend` (±0.40 rad) budget and the twist axis its ±0.04 —
so a step still moves the panels, on the axis that does not narrow the silhouette. No card-specific numbers: every
garment chain gets the same treatment. The centring spring was later set to zero — see Update 6; the per-link swing
budget is described in Update 5 (it replaced the flat `kGarmentMaxBend`).

**Tool fix that came out of this:** `tools/_mmdsim.cpp` negated the Z-axis joint spring for every joint. That is saba's
**PMD** rule; its **PMX** path (`MMDJoint::CreateJoint(const PMXJoint&, …)`) writes every spring unmodified. Applied to a
PMX export the negation turns every +Z centring spring into a destabilising one and drives bodies to their Z limit —
which is why an earlier reading showed the skirt settling 18° off the rest pose. With the flip removed, both the old and
the new export hold the skirt within ~1° of rest (5 s, saba's model), so this change is a guarantee against droop in any
implementation that takes the range, not the explanation of the mismatch still being reported in MikuMikuDance.

## Update 3 — "Original garment" is the default: the PMX carries the card's own drape

The garment-vs-body clipping correction (`FixGarmentIntersections`) used to run on every export. It rewrites garment
vertices that sit inside the skin, which can visibly change a tight garment's authored drape — and the viewer never ran
it, so the exported PMX could differ from the preview. It is now **off by default**: the export keeps the card's own
garment vertices, exactly the drape the viewer shows.

- **CLI:** `--fix-garment-intersections` turns it on. `--no-fix-garment-intersections` (now the default) and
  `CARDBRIDGE_FIX_GARMENT_INTERSECTIONS=0` keep it off; `CARDBRIDGE_FIX_GARMENT_INTERSECTIONS=1` turns it on.
- **Viewer:** Look tab → **Garments → Original garment** is ON by default. Turning it off runs the correction on the
  preview scene (a reload) and on the export after the pose bake, so the preview and the PMX carry the same corrected
  garment. The switch is a pipeline setting, not a card tweak: it is not saved as a card edit.
- **Idempotent:** a second pass on a corrected scene moves nothing. The preview corrects at rest; the export copy from
  the preview is corrected again after the pose bake, which only catches vertices the pose newly buried.

## Update 2 — the leg-follow append removed (the "straight-tube skirt")

After the asymmetric envelope landed, MikuMikuDance still rendered the Kurumi skirt as a narrow, pinned column that did not
use the card's drape at all — even with no VMD or pose applied, at rest pose, with physics off. Diagnosis, confirmed on the
export's own numbers (`A-pose` toggled off, FK recomputed from PMX bytes): the exported garment chain roots carried an
append rotation into the thigh bones (`SkirtBoneL01 → cf_j_thigh00_L` at 75%, `SkirtBoneL07` at 17%, `SkirtBoneM01` at 35%,
right side mirrored) — MegaMMD applies append-rotation formulas at rest too, so the standing pose started by folding every
panel root 15–25° inward, and MikuMikuDance then pinned it that way. Cardbridge's own preview ignored the append, so the
wide flared silhouette rendered perfectly there while the MMD-side file quietly collapsed it. Fix: `AddLegFollow` and the
`kLegFollow` constant are gone entirely. Garment chains now carry **no append rotation and never promote a bone to deform
layer 1**. Validation: regression test updated to assert zero appends and zero layer promotions; MikuMikuDance must be
checked on the next import.

## Systemic findings (garments, hair and accessories together)

After the skirt fix, severe jitter remained in *accessories* as well. Root-caused across six cards:

- **Duplicate physics chains** — a card can resolve the *same* DynamicBone item into two items; the identical chain was
  exported twice on the same bones (Sword-Maiden: the whole skirt twice — 8 identical chain bodies on the same bones, in
  collision with each other). **Fix:** identical bone-index sequences are exported once.
- **4-bit collision group overflow shared a group between chains — and every chain set its bit in every other overflow
  chain's mask**, including its own. Same-chain bodies then collided with themselves (their own links, depth 0 up to
  0.59 on layered panels). **Fix:** colliders are capped at group 13 (14 reserved for hair-fitted twins, 15 limbs), and
  *same group* everywhere is an exclusion (bodies vs bodies, colliders vs bodies, limb colliders vs bodies).
- **Long hair/ornament strands cannot be held by any spring the 120 Hz solver can integrate.** Horn/mane/long-tail
  chains demand 1e3..5e4 vs the bangs ~9e2; the export capped hair springs at 280, so those strands fell to their stops and
  trembled. **Fix:** a demand-based rule — a strand keeps mode 1 ("free dynamics") only while its gravity hold demand is
  under the measured holdable ceiling (~2000 MMD-units); heavier strands are exported bone-aligned (mode 2): the bone holds
  the authored pose exactly, joints keep their envelope, strand swings, solver sees a stable system.
- **Offline replica fixed again:** mode-2 bodies now pinned to their own rest position plus the cumulative shift of their
  kinematic ancestors (MMD's bone-aligned semantics), not to the simulated parent chain (which made them fan out
  nonsensically).
- **Honorable mentions, already in f974745:** garment hold spring; `BakeGarmentSettle` removed; ×1.6 mass removed;
  garment groups per chain; rest-overlap exclusion everywhere.

Result on the six cards (offline Bullet replica at MMD's 120 Hz): **zero rest-buried-but-colliding pairs on all six**
(was up to 206), Sword-Maiden worst-case chain from 12.0 to 2.6 peak units/s, Kurumi's standing-still peak from 9.84 to
3.43 (last-second peak 0.03), Atago to 0.0001 — all skirt/long-hair/ornament chains now hold the authored silhouette.

Remaining known artifacts (small bangs swing settling within ~0.25 units): honest small-strand secondary motion, not
instability, and not a bug.

## Update 2 — the leg-follow append removed (the "straight-tube skirt")

After the asymmetric envelope landed, MikuMikuDance still rendered the Kurumi skirt as a narrow, pinned column that did not
use the card's drape at all — even with no VMD or pose applied, at rest pose, with physics off. Diagnosis, confirmed on the
export's own numbers (A-Pose toggled off, FK recomputed from PMX bytes): the exported garment chain roots carried an
append rotation into the thigh bones (SkirtBoneL01 → cf_j_thigh00_L at 75%, SkirtBoneL07 at 17%, SkirtBoneM01 at 35%; mirrored
on the right side) — MikuMikuDance applies append-rotation rules at rest too, so the standing pose started by folding every
panel root 15–25° inward, and MikuMikuDance then held it there. Cardbridge's own preview ignored the append, so the wide
flared silhouette rendered perfectly there while the MMD-side file quietly collapsed it. Fix: `AddLegFollow` and the
`kLegFollow` constant are gone entirely. Garment chains now carry **no append rotation and never promote a bone to deform
layer 1**. Validation: regression test asserts zero appends across garment chains; MikuMikuDance must be checked on the
next import.

## The two problems this answers

1. **The exported PMX did not preserve the card's authored skirt silhouette.** A wide, flared Koikatsu skirt became a
   narrow, hanging cone in MMD — the panels draped toward vertical under MMD's world gravity instead of holding the
   flare the artist drew.
2. **Large skirts were physically unstable.** Continuous vibration, random twitching, overlapping/self-intersecting
   panels, chains colliding with neighbours' physics, and occasional violent displacement, worst on the Kurumi card.

## Investigation method

The offline replica of MikuMikuDance's physics (`tools/_mmdsim.cpp`, built on Bullet — the same engine MMD uses) was
used to simulate the exported PMX byte-for-byte with MMD's world gravity (`0, -98, 0`) and a 120 Hz solver, and to
sweep parameters on the actual Kurumi export. Single-joint and multi-joint probes isolated every mechanism before any
exporter change was made.

## Root causes found, in order of discovery

1. **The joints between dynamic bodies could not hold against world gravity — they fell past their own rotation
   limits.** The exported 6-DOF spring constraint (MikuMikuDance's Bullet `btGeneric6DofSpringConstraint`) has wide
   enough ranges and a centring spring on the paper, but the solver could not keep the chains inside those limits under
   gravity: the Kurumi skirt rotated **~6°/joint past a ±2.9° joint limit**, settling on the limit and shivering. A
   kinematic-root chain (breast chains) holds fine in the same solver; long dynamic-dynamic chains hanging off a
   kinematic root do not.
2. **`BakeGarmentSettle` baked MMD's gravity hang into the rest pose** (`src/assemble/Pose.cpp`, called only by the
   CLI, never by the viewer preview). That destroyed the authored silhouette before the file was written and is
   fundamentally incompatible with preserving it.
3. **Springs sized for "hold the rest pose against gravity" were far too stiff for the 120 Hz solver to integrate.**
   Empirically, a body of ~2 kg held near its rest pose only below a spring of ~60,000; at 238,000+ (what any
   "sized to hold the flare" formula produces) the chain oscillated and collapsed regardless. The spring stiffness did
   not differentiate the chains' resting behaviour at all — gravity dominated completely at the limits.
4. **Per-link masses were scaled ×1.6** for no physical reason, increasing the inertial torque the chains had to
   fight.
5. **Garment chains had no chain-vs-chain collision at all** — panels of a layered skirt could interpenetrate freely,
   and bodies overlapping at rest launched each other at load.
6. **Every garment body had a full spring on the Y (twist) axis with a tiny inertia** (~0.02 kg·m² for a link):
   `sqrt(K/I) ≈ 150 rad/s`, far above what the 120 Hz solver can track — another shiver source.

## The redesign

Two structural changes, both toward what the game itself does:

### A. Garment chains are exported **bone-aligned** (`physicsMode = 2`, "physics with bone aligned"), not free dynamics

MikuMikuDance's mode 0 rigid body (kinematic anchor on the bone) is kept for the chain root, but the links below it are
no longer free dynamics. In mode 2 the **bone holds the body at its authored place**; the body's rotation is simulated.
The chain stays exactly at the authored silhouette by construction — no falling, no collapsing, no launching — while
the cloth still swings around its joints under gravity, follows the animation with real inertia, and responds to
colliders. This is how the reference MMD models build capes, necklaces, ties and skirts made for their character, and
it is what Koikatsu's DynamicBone does for the skirt in the game (the skirt's resting silhouette is held by its
position spring, and the card's skirt stiffness for this outfit is `1.0` — essentially rigid in the game).

The hair chains keep mode 1 (free dynamics) on purpose — the authored hairstyle is their rest pose and the hair fix
in `docs/HAIR_PMX_PHYSICS.md` validated them in that mode.

### B. The joint spring, envelope, mass and damping are sized from the card's own physics, not from a global constant

- **Envelope** stays `2·asin(1−stiffness)` per link for ordinary strands (the card's own stiffness), capped at
  `kGarmentMaxBend = 0.40 rad`; garment chains use the per-link envelope of Update 5 instead.
  The Kurumi outfit has stiffness ~0.975 → a ±2.9° envelope per link; that is the card's own answer for a rigid skirt.
- **Hold spring** (the centring spring that pulls back toward the authored pose) is sized from the subchain torque it
  must hold: `K = lever·g / droop`, evaluated per joint per link length and mass, with
  `kGarmentHoldDroop = 0.005 rad`, `kGarmentHoldSpringMin = 50`, `kGarmentHoldSpringMax = 500000`.
- **Y (twist) spring** from the same formula (the total envelope is the card's; the twist stays the narrow slot).
- **Mass** is `len/scale·10` like everywhere else (the ×1.6 multiplier is gone).
- **Damping** stays in [0.85, 0.95].
- **Garment bodies get a dedicated collision group per chain**; same-chain bodies never collide (they are jointed),
  and chains that overlap at rest never meet either (layered panels). Everyone else meets. This uses groups 2..14,
  skipping the collider groups — when garment chains outnumber the free groups the extras share one group
  conservatively, never touching the body.

## Result

Exported (CLI) with the new code, the Kurumi export simulates to:

- **0.000 units displacement for every skirt chain; peak speed 0.00** — the authored silhouette is held exactly, with
  no load-time scatter, no shiver, no droop.
- Under a sideways sweep the chain follows the root with ~0.5–1.5° of weighted lag per link — subtle secondary motion
  instead of either rigidity or collapse.
- Chains inherit the card's own stiffness envelope: a stiff card stays close to authored, a loose card swings wide.

## Files changed

- `src/export/PmxPhysics.cpp` — garment chains export mode 2; per-joint hold spring; per-chain collision groups;
  overlapping chains excluded; drop the ×1.6 mass mult and `kGarmentMaxBend`-only behaviour.
- `src/export/PmxPhysics.h` — mode 2 / mode semantics comments record garment behaviour; leg-follow append removed.
- `src/assemble/Pose.cpp` / `Pose.h` / `cli/main.cpp` — `BakeGarmentSettle` removed entirely.
- `tests/cardbridge_tests.cpp` — hang-bake test rewritten as the authored-drape regression
  ("the exported garment keeps the authored drape"); mode-2 regression ("garment chain bodies are bone-aligned");
  validator and crosscheck updated for the per-chain groups and mode semantics.
- `tests/pmx_crosscheck.cpp` — same group/mask semantics for the independent reader.
- `tools/_mmdsim.cpp` (offline replica) — mode 2 bodies simulated correctly: the bone holds the body's position, the
  body keeps its simulated rotation.
- `README.md`, `docs/HAIR_PMX_PHYSICS.md` — cross-references updated.

## Remaining limitations

- **A flared silhouette that is not a gravity equilibrium cannot be held by MMD's 6-DOF impulse solver.** Bullet/saba
  cannot replicate Unity DynamicBone for a dress that "wants" to fall. The bone-aligned mode is what actually holds
  the silhouette; it limits the cloth to rotation around its joints. A Skirt that wants to flare dramatically while
  moving freely will always need either mode 2 ("bone-aligned") or a much stiffer card's own physics — that is the
  format constraint, not an export defect.
- **Layered panels that overlap at rest cannot collide with each other** — Bullet groups are 4-bit per body. The
  current export excludes the overlapping pair (same rule the game's colliders already use), which lets those panels
  pass through each other; other pairs still collide.
- **Per-joint envelope is still derived from the card's stiffness,** not from garment dimensions. A very long skirt
  on a high-stiffness card clips like a rigid cone; a very short loose one behaves like cloth. That matches the game,
  not the preview.
- **Hair (mode 1) is unchanged** — the authored hairstyle there is the rest pose and the hair fix in
  `docs/HAIR_PMX_PHYSICS.md` stands.
- **The MMD load-time touchdown impulse** (a brief initial settle onto the mode-2 joints) is inherent to importing
  any PMX; it settles within ~0.25 s and does not jitter.

## How to verify

1. `cardbridge convert <card> --outfit <N> --library <library_full> --mods <mods> --out <dir>`
2. Open the PMX in MikuMikuDance, play a walking motion clip, and check: the skirt keeps its authored silhouette at
   rest, swings subtly and settles smoothly, does not launch at load, and does not self-intersect the legs.
3. `"0.000"` displacement on the offline simulation is the rest check; `--shift` on the offline sim is the motion check.
