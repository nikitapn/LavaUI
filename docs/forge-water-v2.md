# Forge Planetary Water v2: Hybrid 2.5D Multi-Layer SWE + Bounded MLS-MPM

**Status:** Active implementation (built alongside existing VOF+MAC; `VolumeFlow` / `GpuVolumeFlow` remain intact for comparison and fallback).
**Goal:** Simulate planetary-scale oceans, lakes, rivers, floods, dam breaches, subterranean caves, pressurized tunnels, **and** 3D splashes/pours/waterfalls at **2–7 ms per 50 ms tick** on mid-range GPUs (e.g. RTX 3060), with exact volume conservation and real-time voxel sculpting.

---

## 1. Core Architectural Shift

The v1 [Forge water stack](forge-water.md) pushes large pours, tanks, breaches, and floods into a 3D MAC+VOF Navier-Stokes solver (`VolumeFlow` / `GpuVolumeFlow`). That solver scales as $O(L^3)$ and spends ~90% of its GPU time on ~264 global-barrier multigrid Poisson dispatches per substep just to recover hydrostatic pressure.

**The v2 architecture splits water by physical regime into three tightly-coupled tiers:**

```text
 Tier 1: 0D Reservoirs (O(1))
   Quiet oceans & settled lakes (scalar volume + capacity(h))
        ▲  Exact ΔV boundary portals
        ▼
 Tier 2: GPU 2.5D Multi-Layer SWE (O(L²))
   Sparse 16×16 quadtree tiles, up to 4 vertical layers/column,
   Preissmann slot for pressurized caves & U-pipes
        ▲  Impact waves + calm absorption (exact ΔV)
        ▼  Overfalls, wall spouts, high-Froude detachment
 Tier 3: Bounded GPU MLS-MPM (O(P_max))
   Capped 128k–256k fluid particles, sparse 8³ grid, Tait EOS + APIC
   Pours, waterfalls, 3D splashes
```

| Tier | Owns | Complexity | Target Budget |
|---|---|---|---|
| **Tier 1 — 0D Reservoirs** | Oceans and calm, settled lakes | $O(1)$ per lake per tick | < 0.05 ms |
| **Tier 2 — GPU 2.5D Multi-Layer SWE** | Moving floods, rivers, valleys, tank interiors, caves, submerged tunnels, U-pipes, well pools | $O(\text{active columns})$ — 4 dispatches/substep | 1–5 ms for 250k–1M columns |
| **Tier 3 — Bounded GPU MLS-MPM** | Brush pours, wall spouts, waterfalls, colliding streams, 3D crown splashes | $O(P_{\text{active}})$, hard cap e.g. 131k–262k particles | 1–2 ms |

### Why Hybrid Beats Both Pure 2.5D and Pure MLS-MPM
- **Pure 2.5D SWE** scales to a whole planet in < 5 ms, but pouring into a well only produces surface ripples — no 3D crown splashes or mid-air water-water collisions.
- **Pure MLS-MPM** produces great splashes without a Poisson solve, but is still $O(L^3)$ (~8 particles/cell) and suffers from deep-water EOS stiffness ($\Delta \rho/\rho \approx gH / c_s^2$: a 50 m lake needs $c_s \ge 100\text{ m/s}$ → 15–35 substeps/tick or it bounces like Jell-O).
- **Hybrid 2.5D + Bounded MLS-MPM** eliminates both weaknesses: **bulk/deep water stays in 2.5D SWE** (exact hydrostatic head, $O(L^2)$, zero squish), while **MLS-MPM only ever simulates shallow 0.5–3 m splashes, jets, and pours** where $c_s \approx 15\text{–}20\text{ m/s}$ is rock-solid in just 2–4 substeps and stays strictly under a fixed ~1–2 ms particle cap.

### Non-Destructive Integration Policy
- **Do not remove `VolumeFlow` / `GpuVolumeFlow`.** Build the new solver alongside it (`LayeredFlow`, `GpuLayeredFlow`, `GpuMpmSplash`) gated by `LAVA_FORGE_HYBRID_WATER=1`, reusing the `lf_cms_flood_*` C API, `GpuFloodDraw`, `water.glsl`, and `WaterPages`.
- **Single owner per cubic metre:** All three tiers share exact fixed-point accounting (`kQuantum = 2⁻¹⁶ m³` ≈ 15.26 cm³):
  $$\text{added} + \text{oceanIn} = \text{reservoirs} + \text{layers} + \text{mpmParticles} + \text{pending} + \text{oceanOut}$$

---

## 2. Tier 2: GPU 2.5D Multi-Layer Shallow Water

### 2.1 Dual Coordinate System (Sphere + Flat)
Every active unit is a **`16 × 16` column tile** (`256` columns):
- **Spherical planet (`field.isPlanet()`):** 6-face cube-sphere matching [`PlanetAsset::direction`](../Sources/CLavaForgeCMS/voxel/cms/planet_asset.hpp) and [`water_lattice.hpp`](../Sources/CLavaForgeCMS/voxel/cms/water_lattice.hpp). Columns are strictly radial (`r - datumRadius`), so **gravity is always straight down along the column axis** — eliminating all tilted-gravity artifacts from 3D Cartesian grids. Datum footprint $A_c = \Omega_c R^2$ matches W1/W2.
- **Flat volume (`LFOcean::flat`):** Single face (`face = 0`), Cartesian `(x, z)` tiles, vertical axis `+y`, uniform area $A_c = h_L^2$.

### 2.2 Sparse Quadtree Tiles (2:1 Graded)
Tiles are keyed by `(face, tx, tz, level)` with `level ∈ [0..4]`:

| Level | Column spacing (1 m base) | Tile span | Typical role |
|---:|---:|---:|---|
| 0 | 1.0 m | 16 m | Sculpted cuts, wall holes, narrow tunnels, cave mouths, active wells |
| 1 | 2.0 m | 32 m | Steep canyons, medium streams |
| 2 | 4.0 m | 64 m | Broad river valleys, large dam-break fronts |
| 3 | 8.0 m | 128 m | Flood plains, large draining basins |
| 4 | 16.0 m | 256 m | Continental runoff |

In 2D, going from `level 0` → `level 2` gives **16× fewer cells × 4× larger CFL $\Delta t$ = 64× speedup** even on thin free-surface floods.

### 2.3 GPU Data Structures (2.5D SWE)

#### Column Layers (`K = 4` Max Vertical Intervals per Column)
Each column holds up to `K = 4` disjoint open-space intervals sorted bottom-to-top (`floor[0] < ceil[0] < floor[1] < ceil[1] ...`):

```glsl
// 32 bytes/layer -> 128 bytes/column -> 32 KiB per 16x16 tile.
// 4,096 active tiles (1,048,576 columns) fit in 128 MiB VRAM.
struct ColumnLayer {
  float floorY;      // rock bed elevation (m); >= ceilY marks unused
  float ceilY;       // rock roof elevation (m); +1e30 for open sky
  uvec2 waterQ;      // 64-bit exact fixed-point volume (units of 2^-16 m^3)
  float head;        // piezometric head H (m), computed in P_HEAD
  float outScale;    // donor clamping factor in [0, 1]
  uint  flags;       // VALID, OPEN_SKY, BOUNDARY, ROOFED, DISPERSE_FILM
  float filmAge;     // shallow moving-film age (optional W7 cleanup)
};
```

#### Horizontal Portals (`P = 4` per Shared Column Edge)
A tall open tank (`[0, +∞]`) facing a stone wall with a submerged tunnel (`[2, 5]`) and dry top (`[20, +∞]`) needs 1-to-many connections. Each `+X` and `+Z` column edge owns up to `P = 4` portals (owned once → guaranteed antisymmetric conservation):

```glsl
// 24 bytes/portal.
struct Portal {
  uint  packedLayers; // bits 0..3: layerA, 4..7: layerB, 8..15: flags (DROP_A, DROP_B, CLOSED)
  float sillY;        // max(floorA, floorB) refined by shared-face SDF
  float lintelY;      // min(ceilA, ceilB) refined by shared-face SDF (+1e30 if open sky)
  float aperture;     // [0, 1] open fraction (4 SDF sub-samples across shared face)
  float fluxQ;        // signed discharge (m^3/s), positive A -> B
  int   paidQuanta;   // exact fixed-point transfer this substep (signed)
};
```

Cross-face cube seams and 2:1 level transitions live in a compact `SeamPortal[]` array (~1–2% of portals).

### 2.4 Physics: Hydrostatic + Preissmann Slot + Orifice Flux

1. **Piezometric Head (`P_HEAD`):** Let $H_{\text{open}} = \text{ceilY} - \text{floorY}$ and $d = \text{waterQ} \cdot q / A_c$:
   - **Open / partially filled ($d \le H_{\text{open}} - \delta$):** $H = \text{floorY} + d$.
   - **Smooth ceiling neck ($H_{\text{open}} - \delta < d \le H_{\text{open}}$, $\delta = \min(0.15 H_{\text{open}}, 0.25\text{ m})$):** $C^1$ quadratic transition prevents pressure ringing on roof impact.
   - **Pressurized cave/tunnel ($d > H_{\text{open}}$, Preissmann Slot):**
     $$H = \text{ceilY} + \frac{d - H_{\text{open}}}{\alpha}, \qquad \alpha = 0.02$$
     Pressurized wave speed $c_p = \sqrt{g H_{\text{open}} / \alpha}$ (~38 m/s for a 3 m tunnel → 4 substeps per 50 ms tick at 1 m). Extra slot volume stays inside `waterQ` and drains back out exactly.
   - **Reservoir boundary layers (`BOUNDARY`):** Clamped to owning lake elevation $H_{\text{res}}$; difference after each tick trades directly with the 0D basin.

2. **Portal Flux (`P_FLUX`):**
   - **Overfall detection:** Side `B` is a free overfall (`DROP_B`) if `floorB + dB < sillY - 1.5 m` and `floorB < sillY - 1.5 m`. Set $H_B^{\text{eff}} = \text{sillY}$ (atmospheric exit, Torricelli discharge, no suction from below).
   - **Wetted orifice area:** $h_{\text{eff}} = \text{clamp}(\max(H_A^{\text{eff}}, H_B^{\text{eff}}) - \text{sillY},\; 0,\; \text{lintelY} - \text{sillY})$, $A_p = w \cdot h_{\text{eff}} \cdot \phi$.
   - **Semi-implicit momentum + Manning drag:**
     $$Q^* = Q^n + \Delta t \, g \, A_p \frac{H_A^{\text{eff}} - H_B^{\text{eff}}}{\ell}, \qquad Q^{n+1} = \frac{Q^*}{1 + \Delta t \left(k_{\text{drag}} + \frac{n_M^2 g |Q^*|}{A_p \max(h_{\text{eff}}, 0.05)^{4/3}}\right)}$$
     Clamp $|Q^{n+1}| \le A_p \min\!\big(v_{\max},\; 0.85 \sqrt{2 g \max(|\Delta H|, h_{\text{eff}})}\big)$.
   - **Donor clamping:** Compute `outScale = min(1, waterQ / totalOutQ * (1 - 1e-6))`, then `paidQuanta = floor(|Q| * dt / kQuantum * donor.outScale)`.

3. **Conservative Gather (`P_ADVECT`):**
   - Each layer gathers `±paidQuanta` across interior and seam portals.
   - For `DROP` portals, outgoing `paidQuanta` do **not** teleport to the lower column — they feed the **MLS-MPM emitter** (Section 3.3).

---

## 3. Tier 3: Bounded GPU MLS-MPM (3D Pours, Waterfalls & Splashes)

Modeled directly on the fluid formulation in Yuanming Hu's [taichi_mpm](https://github.com/yuanming-hu/taichi_mpm) (Hu et al., SIGGRAPH 2018), adapted for sparse Vulkan compute bricks and exact mass coupling with Tier 2.

### 3.1 Particle & Sparse Grid Representation
Because water is an isotropic fluid, we drop the $3 \times 3$ deformation gradient $\mathbf{F}_p$ entirely and track only the **scalar volume ratio $J_p = \det(\mathbf{F}_p)$** plus the APIC affine velocity matrix $\mathbf{C}_p$:

```glsl
// 80 bytes/particle (or 64 bytes with fp16 C matrix).
// At cap P_max = 131,072 particles -> 8-10 MiB VRAM.
// At cap P_max = 262,144 particles -> 16-20 MiB VRAM.
struct MpmParticle {
  vec3  pos;          // planet-space position (m)
  float J;            // volume ratio det(F), rest = 1.0, clamped [0.6, 1.5]
  vec3  vel;          // velocity (m/s)
  float submergeAge;  // seconds spent calmly submerged in a 2.5D layer
  mat3  C;            // APIC affine velocity gradient
  uint  waterQ;       // exact fixed-point volume in units of 2^-16 m^3
  uint  flags;        // bit 0: ACTIVE, 1: FRESH_SPLASH, 2: JET
};
```

**Sparse `8³` MPM Grid Bricks:**
- Grid spacing $\Delta x_{\text{mpm}} = 0.5\text{ m}$ (configurable `0.25–1.0 m`).
- Only `8³` bricks containing active particles (+1-brick padding for the `3×3×3` quadratic B-spline stencil) exist in a GPU brick hash table (default `maxBricks = 1024` = **16 MiB** grid + **10 MiB** for 131k particles = **~26 MiB** total VRAM; scales to ~74 MiB at `maxBricks = 4096`).
- Each MPM grid node stores `(mass, momentum.xyz)` as fixed-point `ivec4` (works on every Vulkan 1.1+ GPU via integer `atomicAdd`) plus cached `BrickField` terrain `(sdf, normal.xyz)` sampled once when the brick is created or edited.

### 3.2 MLS-MPM Substep (`P_MPM_P2G` → `P_MPM_GRID` → `P_MPM_G2P`)
Runs 2–4 substeps per 50 ms tick (since bounded splashes/jets never build 50 m hydrostatic head, artificial sound speed $c_s \approx 18\text{ m/s}$ gives $\Delta t \approx 8\text{–}12\text{ ms}$ with zero Jell-O squish).

1. **`P_MPM_P2G` (Particle-to-Grid, quadratic B-spline `3×3×3`):**
   - For particle $p$ with rest volume $V_p^0 = \text{waterQ} \cdot q$, mass $m_p = \rho_0 V_p^0$:
   - **Tait Equation of State** (clamped $\ge 0$ so airborne water breaks cleanly into droplets instead of pulling under tension):
     $$P_p = \max\!\left(0,\; K \left(J_p^{-\gamma} - 1\right)\right), \qquad \gamma = 7,\; K = \frac{\rho_0 c_s^2}{\gamma}$$
   - **MLS-MPM stress + APIC affine momentum** ($D_p^{-1} = \frac{4}{\Delta x^2} \mathbf{I}$):
     $$\mathbf{A}_p = \left(-\frac{4 \Delta t}{\Delta x^2} V_p^0 J_p P_p \mathbf{I} + \frac{4 \Delta t}{\Delta x^2} V_p^0 \mu (\mathbf{C}_p + \mathbf{C}_p^T)\right) + m_p \mathbf{C}_p$$
   - Scatter to the `3×3×3` nodes around $\mathbf{x}_p$ using quadratic B-spline weights:
     $$m_i \mathrel{+}= w_{ip} m_p, \qquad \mathbf{P}_i \mathrel{+}= w_{ip} \big(m_p \mathbf{v}_p + \mathbf{A}_p (\mathbf{x}_i - \mathbf{x}_p)\big)$$

2. **`P_MPM_GRID` (Grid Velocity, Gravity, Terrain & 2.5D Surface Coupling):**
   - For each active node with $m_i > 0$:
     - $\mathbf{v}_i = \mathbf{P}_i / m_i + \Delta t \mathbf{g}(\mathbf{x}_i)$, plus quadratic air drag ($v_t = 20\text{ m/s}$).
     - **Terrain SDF collision (`BrickField`):** If $\text{sdf}_i < 0$, project out inward normal velocity ($\mathbf{v}_i \leftarrow \mathbf{v}_i - \min(0, \mathbf{v}_i \cdot \mathbf{n}_i)\mathbf{n}_i$).
     - **2.5D water-surface reaction:** If node $i$ lies inside or at the surface of a wet 2.5D layer, apply upward/radial hydrodynamic reaction force so plunging jets rebound into a real 3D splash crown while injecting radial momentum into the 2.5D layer's portals.

3. **`P_MPM_G2P` (Grid-to-Particle + Volume Ratio Update):**
   - Gather $\mathbf{v}_p^{n+1} = \sum_i w_{ip} \mathbf{v}_i$ and $\mathbf{C}_p^{n+1} = \frac{4}{\Delta x^2} \sum_i w_{ip} \mathbf{v}_i (\mathbf{x}_i - \mathbf{x}_p)^T$.
   - Update scalar volume ratio:
     $$J_p^{n+1} = \text{clamp}\!\big(J_p^n \cdot (1 + \Delta t \cdot \text{tr}(\mathbf{C}_p^{n+1})),\; 0.6,\; 1.5\big)$$
   - Advect $\mathbf{x}_p^{n+1} = \mathbf{x}_p^n + \Delta t \mathbf{v}_p^{n+1}$.

### 3.3 Exact Two-Way Coupling: Tier 2 (2.5D SWE) ↔ Tier 3 (MLS-MPM)

1. **Emission (`2.5D → MLS-MPM`):**
   - **Brush Pour:** Spawns particles inside the brush sphere (`~8` particles per $\Delta x_{\text{mpm}}^3$ cell), each assigned exact `waterQ`.
   - **Overfalls & Wall Spouts:** `DROP` portals emit MPM particles with outward velocity $Q / A_p$ and `J = 1.0`.
   - **Budget back-pressure:** Above 90% of `P_max`, dynamically coarsen `kParticleQuantum` or fall back to direct ballistic deposit for distant off-camera falls — mass stays exact and frame time stays bounded.
2. **Absorption (`MLS-MPM → 2.5D`):**
   - Particles resting on dry ground or calmly submerged in a 2.5D layer (`|v_p - v_layer| < 1.0 m/s` for `0.25 s`) atomically add `particle.waterQ` into `layer.waterQ` and recycle their particle slot.

---

### 3.4 Springs

A spring is a point that gives a steady flow (0.1 to 200 m³/s): where a
river starts. In the editor, cycle the sculpt operation to **Spring** and
click the ground. The slider sets the selected spring's flow, and that of
the next one placed; clicking a spring selects it.

- **Owner.** Springs are the scene's (`VoxelConfig.springs`), so undo and
  `scene.json` cover them and water checkpoints do not. The engine compares
  them with what each flood last got every tick (`syncSprings`).
- **Solver.** `HybridWater::feedSprings` adds each tick's water straight to
  the 2.5D layers, over a disc wide enough that no column rises more than
  5 cm a tick. The part of a quantum left over is carried to the next tick.
  It counts as poured water, so the volume balance stays exact.
- **Limits.** A spring in solid rock gives nothing, and one in a sealed cave
  stops at 10 m of pressure. A flood with springs never pages out.

On open ground the water spreads into a sheet, and films thinner than 5 cm
soak in (`LAVA_FORGE_FILM_SECONDS`), so a small spring ends in a wet patch.
It takes a channel to carry a river down to a lake or the sea.

## 4. Terrain Integration (`BrickField`)

- **2.5D Column Extraction (on tile wake or edit log cursor advance):**
  Sphere-trace each column in dirty `16×16` tiles against `BrickField::density` to find rock→air (`floorY`) and air→rock (`ceilY`) crossings with linear root refinement (~1 cm precision). Merge-walk adjacent columns to build `Portal` intervals and sample 4 SDF points on each shared face for `aperture`.
  - Existing water remaps conservatively onto overlapping new intervals (rising bed raises head → pushes water out; vanished cave pushes water to nearest open layer or `pending_`).
- **MLS-MPM Brick SDF Cache:**
  Whenever a new `8³` MPM brick is activated (or touched by an edit), sample `BrickField::density` and central-difference normal once at its `8³` grid nodes.

---

## 5. GPU Compute Schedule & Performance Budget

```text
[Once per tick — dirty tiles & MPM bricks only]
  0. Upload dirty 2.5D tiles / new MPM brick SDFs / incremental W1 basin levels

[Tier 2 — 2.5D Multi-Layer SWE: 2–4 substeps]
  1. P_SWE_HEAD        (16x16 / active tile)     — hydrostatic + Preissmann slot head
  2. P_SWE_FLUX        (16x16 / active tile)     — interior portal flux + donor outScale
  3. P_SWE_SEAM_FLUX   (64 / 64 seam portals)    — cross-face & 2:1 graded portals
  4. P_SWE_ADVECT      (16x16 / active tile)     — exact gather + emit DROP portals to MPM

[Tier 3 — Bounded MLS-MPM: 2–4 substeps (skipped when activeParticles == 0)]
  5. P_MPM_CLEAR       (8x8x8 / MPM brick)       — zero active MPM grid nodes
  6. P_MPM_P2G         (active particles)        — Tait EOS + APIC quadratic B-spline scatter
  7. P_MPM_GRID        (8x8x8 / MPM brick)       — gravity + SDF wall + 2.5D splash reaction
  8. P_MPM_G2P         (active particles)        — gather v, C, J + absorb calm into 2.5D

[Once at end of tick]
  9. P_SUMMARY         (32 B/tile + 64 B MPM)    — mass, peak speed, neighbor wake masks
 10. P_SURFACE         (visible/dirty only)      — 2.5D quads + MPM Surface Nets + optical map
```

### Expected Performance (RTX 3060 Laptop Baseline)

| Scenario | Current VOF+MAC | Hybrid 2.5D SWE + Bounded MLS-MPM |
|---|---|---|
| **Dispatches / substep** | ~280 (full GPU barriers) | **4 (SWE) + 4 (MPM)** = **8 total** |
| **Pouring into a deep well** | ~15–60 ms (grows with well depth) | **~1.5 ms** (well = 2.5D, pour & crown splash = ~30k MPM particles) |
| **241k m³ tank + wall hole + puddle** | 112.7 ms (OVER) | **~1.2 ms** (tank + puddle = ~25 SWE tiles; jet + splash = ~20k MPM particles) |
| **1M active planetary columns + waterfalls** | Impossible (>10 s / OOM) | **~5–6 ms** (~4 ms SWE + ~1.5 ms capped MPM) |

---

## 6. Rendering & Underwater Optics (`CLavaForgeRender`)

Reuses Forge's existing `GpuFloodDraw` indirect draw buffer and [`water.glsl`](../Sources/CLavaForgeRender/shaders/water.glsl) PBR water shading:

1. **2.5D Surface Mesh (`flood.frag`):**
   - Wet, non-roofed layers emit smooth heightfield quads. Neighbouring columns are one sheet wherever their water touches, however steep the step between them, so a wave's front has no holes in it.
   - At its edge the sheet runs on to the middle of the dry column beside it, as the optical map's depths do: down to that column's bed, or level into a bank for the terrain's depth to cut. Shores and fronts are lines, not the columns' staircase.
   - Where the ground drops away by more than a slope of 3 per column, the sheet ends in an upright lip, and the MPM jet or fall takes over. Never where water already stands against the edge.
2. **MLS-MPM Splash & Jet Mesh:**
   - `P_MPM_P2G` already computes a smooth quadratic B-spline nodal mass field $m_i$ on the sparse `8³` MPM bricks every substep. Run a copy of [`volume_surface.comp`](../Sources/CLavaForgeCMS/shaders/volume_surface.comp) on $m_i / m_{\text{rest}}$ over active MPM bricks (< 0.5 ms), shaded with [`flood.frag`](../Sources/CLavaForgeRender/shaders/flood.frag).
3. **2.5D Layered Underwater Optics ([`voxel_body.glsl`](../Sources/CLavaForgeRender/shaders/voxel_body.glsl)):**
   - Pack a camera-centered `256 × 256 × 4` `RGBA16F` texture array (2 MiB) holding `(floorY, surfaceY, roofFlag, unused)`.
   - Replace the 32-step 3D raymarch (`floodPath`) with **4 texel fetches** per terrain pixel: dry caves beneath lakes stay 100% dry without `kBedMargin = 4.0` hacks.

---

## 7. Phased Implementation Plan

All new files live alongside `volume_flow.*` (`layered_flow.*`, `gpu_layered_flow.*`, `gpu_mpm_splash.*`, `layered_flow.comp`, `mpm_splash.comp`). Existing `VolumeFlow` / `GpuVolumeFlow` and all `CmsVolume*` tests remain untouched.

| Phase | Deliverable | Acceptance Check |
|---|---|---|
| **H1 — 2.5D SWE Core (CPU + GPU)** *(done)* | `LayeredFlow` & `GpuLayeredFlow` (`16×16` tiles, `K=4` layers, `Portal`s, Preissmann slot, exact `2⁻¹⁶ m³` conservation, flat + cube-sphere) | Zero quanta error; resting pool at `0 m/s`; U-pipe equalizes via Preissmann slot; 242k m³ wall-hole tank at **1.40 ms/tick**; 1.1M active columns at **16.6 ms/tick** |
| **H2 — Bounded GPU MLS-MPM Core** *(done)* | `GpuMpmSplash` (sparse `8³` bricks, `taichi_mpm` fluid Tait EOS + APIC, `BrickField` SDF collision, exact particle mass accounting) | 131k-particle dam break at **4.46 ms/tick** (`37 MiB` VRAM with compaction buffer); well pour creates 3D splash crown |
| **H3 — Two-Way SWE ↔ MLS-MPM Coupling** *(done)* | `HybridWater` (`DROP` portal emission, brush pours, surface splash reaction, calm absorption + slot compaction, unified Surface Nets + heightfield mesh, optical grid, `LAVA_FORGE_HYBRID_WATER=1` editor hookup) | Deep-well pour splashes & absorbs with 0-quanta drift; wall-hole tank emits MPM jet into splashing puddle at **2.16 ms/tick** (`50 MiB` VRAM); continuous waterfall recycles slots under tight particle cap |
| **H4 — Incremental W1 Reservoirs & Planet Mode** *(done)* | Radial cube-sphere coordinates, 3-edge-colored cross-face `SeamPortal`s (CPU + GPU `P_SEAM_FLUX`/`P_SEAM_ADVECT`), O(1) shoreline-only lake boundaries with changed-tile filtering, wet-column radial optical grid, rock-wall shoreline extrapolation | Cube-sphere `+X -> +Y` seam transfers `426.59 m³` (CPU) vs `426.39 m³` (GPU) with 0-quanta drift; 1 km × 1 km lake + shore pocket stays at **6 tiles (6/6 sleeping, 0.07 ms/tick)**; 3 simultaneous crater-lake breaches on a 1 km planet stay at **21 tiles** with 0 validation errors |
| **H5 — Quadtree Levels & Persistence** *(done)* | 2:1 graded quadtree levels (`level 0..4`), cross-level `SeamPortal` flux (CPU + GPU with greedy conflict coloring), `.water` v2 checkpoint pages (`WaterPages` kinds 5 & 6 wired into `lf_cms_checkpoint_save/open/attach`), dense MPM Surface Nets & planet tile directory | Save/reload mid-flood preserves exact 0-quanta volume across 2.5D SWE + 3D MPM particles + emitters; 2:1 L0→L1 flow matches (`CPU=105.75 m³`, `GPU=106.11 m³`); 10.24 km river (160 level-2 tiles) runs at **~2.1 ms/tick** (`63.4 MiB` VRAM) |

### Running in the Editor (H3)

```sh
./build-debug.sh --product LavaForgeEngine
LAVA_FORGE_HYBRID_WATER=1 LAVA_CLIENT=1 ./run-debug.sh LavaForge Examples/ForgeTerrain
```

`LAVA_FORGE_HYBRID_WATER=1` enables the Water sculpt brush alongside the v2 hybrid solver without modifying `LAVA_FORGE_VOLUME_FLOW=1` (legacy VOF+MAC). Run the unit tests and GPU benchmarks with:

```sh
ninja -C build Sources/CLavaForgeCMS/cms_tests
build/Sources/CLavaForgeCMS/cms_tests --gtest_filter='CmsLayeredFlow*:CmsMpmSplash*:CmsHybridWater*'
```
