# DanceXR hair / eye material rendering — root cause and fix (0.18.31)

## Reproduction

Card `C:\Users\pepsi\Downloads\768707252-07dab30e-567f-4367-81a2-fe91384d1235.png`
(reader filename `72623530_p2`; Tainaka Ritsu, K-On!). Exported with CardBridge 0.18.30
and loaded in DanceXR HD (`DanceXR 2027.1.5034`). MMDX renders the same PMX correctly.

DanceXR shows two distinct faults:

1. Hair is two-tone: the front side locks are golden while the base hair (crown/back/side) is
   black; the dark base layer also shows through inside the eye sockets.
2. Around the yellow irises the whole eye opening is black (the sclera disappears).

## Root cause 1 — baked-lit hair exported diffuse (0,0,0) + ambient (1,1,1)

`MmdMaterialLook` writes every baked-lit material (all hair, and `--bake-lit`) as
`diffuse = (0,0,0), ambient = (1,1,1)` so MMD shows the baked texture unlit:
MMD computes `texture * (diffuse * 154/255 + ambient) = texture * 1`.
Accessory hair (`outfit0.acc*`) had a special case keeping its diffuse white instead.

DanceXR's PMX importer reads the material diffuse colour and PBR multiplies the texture by it
(the actor even has an "Ignore Diffuse Color" troubleshooting option). So base hair
(`diffuse = 0`) renders black, while accessory hair (`diffuse = 1`) renders normally: the
gold/black two-tone hair. This identifies the issue on cards that mix base hair and hair
accessories (the reporter's card: `hair.back`/`hair.side` diffuse 0 + `outfit0.acc00/01`
front hair diffuse 1); cards whose visible hair is all accessory hair keep working, which is
why the fault only appears on some models.

The dumped DanceXR actor settings for the card confirmed this: all four hair materials are
category Hair / forced transparent (the "hair" name hint), while the duplicated submeshes are
not the cause; diffuse is the only difference between the gold and black layers.

## Root cause 2 — transparent eye white dropped by DanceXR's transparent depth prepass

0.18.20 made every face-ink material in the transparent queue blended (`diffuse alpha 0.99`)
to fix MMD's opaque eye white depth-cutting the iris. In DanceXR that puts the eye white in
the transparent set: HD/RT's transparent depth prepass keeps only the top transparent layer
(the iris disc), discards the eye white underneath it, and the transparent background of the
iris texture then shows the dark inside of the head — the sclera turns black. The old
0.7.11 export had `eye white alpha = 1.0` and rendered fine in DanceXR.

## Fix

- **Baked-lit materials (`MmdMaterialLook`):** write neutral white `diffuse` and
  `ambient = 1 - 154/255 = 101/255` for every baked-lit material (accessory hair included).
  With MMD's 154/255 light this still sums to exactly 1.0 in MikuMikuDance. In the PMX writer a
  flat white toon ramp is assigned to baked-lit materials (`ToonTexture` dedupes it with the
  white face-ink ramp) so MMD's toon lookup does not shade the baked pixels a second time.
  The CardBridge plain/MMD viewer computes `min(1, diffuse * 154/255 + ambient)`, which is
  unchanged at 1.0.
- **Opaque-texture face paints (`MmdMaterialLook`):** a face-ink material whose own texture is
  fully opaque (the eye white) no longer joins the transparent pass; it stays diffuse alpha 1.0
  and exits DanceXR's transparent depth prepass.
- **Iris lift (`LiftIrisOverEyeWhite`, called from `Assemble`):** iris vertices (`toon_eye*`,
  never the `toon_eyew*` eye white/lash/brow/nose family) are moved 2.5 mm along their normals
  at assembly, keeping MMD's opaque eye white from depth-cutting the iris where the eyeball
  curves in front. Per-bone rest frames (`SceneVertex::local`) are updated so `Reshape` keeps
  the lift. Only vertices used solely by iris submeshes move.

## Verification

- Export of the reporter's card with 0.18.31: base and accessory hair materials all carry
  `diffuse = (1,1,1,1)`, `ambient = (0.396,0.396,0.396)` and the white toon ramp; eye white is
  `diffuse alpha = 1.0`; iris material stays blended (`0.99`) with its vertices 2.5 mm in front.
- `cardbridge_tests.exe` (updated bakedLit and face-paint tests, new iris predicate/lift test)
  and `cardbridge_format_tests.exe` pass.
- The as-exported plain viewer (`--gpu-view`) on the card shows the sclera behind the iris.
