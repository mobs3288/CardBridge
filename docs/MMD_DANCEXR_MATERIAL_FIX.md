# DanceXR face / hair material rendering — root cause and fix (0.18.31–0.18.32)

## Reproduction

Card `C:\Users\pepsi\Downloads\768707252-07dab30e-567f-4367-81a2-fe91384d1235.png`
(reader filename `72623530_p2`; Tainaka Ritsu, K-On!). Exported with CardBridge and loaded in
DanceXR HD (`2027.1.5034`). MMDX renders the same PMX correctly.

DanceXR showed three distinct faults on the way to the fix:

1. Hair was two-tone: the front side locks golden while the base hair was black (fixed in 0.18.31).
2. The whole eye area was black around the yellow irises, the eyebrows rendered as thick orange
   arcs and the nose line as a black blob (the face-ink layers rendered opaque).
3. The eyebrows/lashes looked thicker than the card and blinking showed the yellow iris poking
   through the closed eyelid (fixed in 0.18.32).

## Root cause 1 — baked-lit materials exported with diffuse (0,0,0) (fixed 0.18.31)

`MmdMaterialLook` wrote every baked-lit material (all hair, and `--bake-lit`) as
`diffuse = (0,0,0), ambient = (1,1,1)`. MMD computes `texture * (diffuse * 154/255 + ambient) =
texture * 1`, but DanceXR's PBR material multiplies the texture by the material's diffuse, so the
base hair rendered black while accessory hair (which kept diffuse 1) stayed coloured.

**Fix:** all baked-lit materials write white `diffuse` and `ambient = 1 - 154/255 = 101/255` (the
same unlit value in MMD, texture-coloured in DanceXR) plus a flat white toon ramp so MMD's toon
lookup cannot shade the bake twice.

## Root cause 2 — DanceXR puts face paints in opaque Skin/Eyes name categories (fixed 0.18.32)

The 0.18.31 eye-white theory (the eye white being blended and dropped by DanceXR's transparent
prepass) was incomplete. Making the eye white opaque did not fix the eye area because the black
came from **all** the alpha-masked face-ink layers, the iris most visibly: the iris mesh is the
same disc as the eye white, so an opaque iris covers the whole sclera with its black RGB
background.

DanceXR 2027 assigns a PMX material's category from **material/texture name keywords before
texture alpha**:

- the face paints carry the `head/` part prefix (a body/skin name keyword) and their textures are
  named `*eye*` / `*eyeline*` / `*eyewhite*` (the Eyes keyword);
- so eyeline, brow, nose line, iris and eye white landed in DanceXR's opaque **Skin** / **Eyes**
  category shaders, which ignore the PNG alpha channel;
- the transparent texels of those textures carry RGB 0 (the brow carries brown RGB), so each decal
  mesh painted as a solid quad: iris disc = black eye socket, eyeline disc = black ring, brow
  strip = thick orange arc, nose line = black drop.

Evidence:

- The actor settings JSON DanceXR saved for the export showed the face paints in categories 2/4
  (Skin/Eyes) with `Force Transparency = 0`, while the hair sat in the Hair/transparent category.
- Recolouring only the alpha-0 texels of the eyeline texture magenta and the iris texture green
  turned the eye area magenta/green in DanceXR: the alpha channel was being ignored, not the RGB.
- Adding a known transparent keyword (`shadow` or `hair`, per DanceXR's documented name hint) to
  the face-ink material names made DanceXR move them to its transparent category and render the
  sclera, lashes, brows and nose line correctly.

The 0.7.11 export of the same card also renders black eyes in DanceXR 2027.1.5034 (its material
names and texture names are the same), so this is a DanceXR 2027 categorisation rule rather than a
regression from CardBridge 0.18.x.

**Fix (general, not card-specific):**

- `FaceInkNeedsShadowName` (Exporter.h): a face-ink material that is alpha-blended (`diffuse.w <
  1`) and whose texture is not fully opaque gets a ` shadow` suffix on its PMX material name and
  English name. MMD/MMDX ignore material names; DanceXR reads `shadow` as a transparent keyword and
  uses its transparent category shader so the texture alpha blends correctly.
- The fully opaque eye white (opaque texture) stays unrenamed: DanceXR keeps it in its opaque Eyes
  category (out of the transparent depth prepass that would drop it behind the iris), while the PMX
  exports it blended again for MMD (`diffuse alpha 0.99`) so an opaque eye white cannot depth-cut
  the iris. This removes the need for the 0.18.31 iris lift; `LiftIrisOverEyeWhite` is deleted.
- Face-ink materials no longer write diffuse above 1.0. The old `255/154` diffuse boost (to cancel
  MMD's 154/255 light) overbrightened the ink in DanceXR, which multiplies the texture by diffuse
  alone (orange brows, blown-out irises). They now write `diffuse = colour` (in 0..1) and `ambient
  = colour * 101/255`: MMD still computes `colour * 154/255 + colour * 101/255 = colour`, matching
  the unlit output, while DanceXR shows the authored ink colour.

## Blink and thickness (fixed 0.18.32)

- With the face paints rendering opaque, each decal painted its whole quad: the brows/eyeline
  looked thicker than the card and the black slabs moved oddly during blinking. Once transparent,
  the authored ink shapes and thickness show correctly.
- The iris still showed as a small yellow/black wedge through the closed eyelid during blink: the
  0.18.31 `LiftIrisOverEyeWhite` moved the iris 2.5 mm in front of the eyeball, enough to protrude
  through the closed eyelid. Removing the lift (the eye white is blended again in MMD and cannot
  depth-cut the iris there; DanceXR keeps the opaque-texture eye white opaque) restores clean
  closed-eye frames with only the lash line visible.

## Verification

- Exported the reporter's card with 0.18.32: `eyeline`, `mayuge`, `noseline`, `iris` (and hidden
  `eyeline_low`) material names end with ` shadow`, carry `diffuse = (1,1,1,0.99)` / `ambient =
  0.396`; eye white keeps its name, `diffuse alpha = 0.99`, and texture
  `cf_m_eyewhite_create_result_40.png`.
- Loaded that export in DanceXR 2027.1.5034 (clean scene, ASCII actor path): open-eye frames show
  the white sclera, thin lashes, dark thin brows and subtle nose line matching MMDX/card; a blink
  frame shows clean closed eyelids (thin lash lines, no iris poke-through); hair renders brown as
  fixed in 0.18.31.
- `cardbridge_tests.exe` (21358 checks) and `cardbridge_format_tests.exe` (100 checks) pass.
