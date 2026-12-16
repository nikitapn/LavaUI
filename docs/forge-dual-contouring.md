# Forge voxels: making Dual Contouring the planet mesher

Status: design, nothing implemented. Read
[adaptive voxels](forge-adaptive-voxels.md) first for the cut, the 2:1
balance and the stitching rules this builds on.

## Why

Cubical Marching Squares (CMS) is the default mesher and it is watertight at
every LOD transition, but it emits about 2.5× the triangles of Dual
Contouring (DC) on the same cut. On `Refined.planet` with the gullies recipe,
100 m above the ground, CMS emits 721,760 triangles and DC 289,032. DC is
already implemented on the CPU and in Vulkan, but at LOD transitions it shows
what look like cracks. Fixing those would make DC usable for planets, halve
upload bytes (see the descent table in the adaptive voxels doc) and leave room
under the triangle count that low pixel errors currently blow through.

The first guess was to switch to Manifold Dual Contouring (MDC). The
measurements below say the "cracks" are something else, and that MDC is
not the first step.

## What the cracks are

### They are not holes

A probe counted unpaired mesh edges (positions welded at 1/256 m) on
`Refined.planet` with `Gullies.procedural`. It descended from 700 m to 25 m
above the ground at pixel error 32, comparing an incrementally refreshed
volume against a fresh generate at each stop. It ran on the CPU and on the
RTX 3060 Laptop through `lf_cms_set_use_gpu`.

| Mesher | Device | Unpaired edges, incremental | Unpaired edges, fresh |
|---|---|---:|---:|
| CMS | CPU and Vulkan | 0 at every stop | 0 at every stop |
| DC | CPU and Vulkan | 0 at every stop | 0 at every stop |

DC enumerates minimal edges over the balanced cut, emits a quad or a collapsed
triangle per edge and gives every owner the same cell vertex. That already
makes it watertight, as `CmsStamp.DualContouringProducesWatertightUniformAndAdaptiveMeshes`
and `CmsGpuBrickMesh.DualContourMatchesCpuOnBoxAndPlanet` check.

### They are folded triangles

A triangle counts as folded when its normal opposes every edge neighbour's
normal: their dot product is below −0.5 and the triangle has at least two
neighbours. The renderer culls such a triangle as a back face, so a fold reads
as a slit even in a closed mesh.

The tables in this note use that first definition. It misses a flipped quad,
whose two triangles agree with each other across the diagonal. The tests in
`tests/test_dual_contour.cpp` therefore count a triangle opposed by at least
two neighbours. A triangle beside a genuine crease has only one, so creases
still don't count. Under that rule the ridged view folds 2,494 DC triangles
against 105 for CMS, and the built-in planet view 27 against a ceiling of 30.

| Scene, cut | CMS folded | DC folded |
|---|---:|---:|
| Refined.planet + gullies, 100 m, view LOD | 11 of 721,760 | 1,034 of 289,032 (0.36%) |
| Terrain (256), view LOD | 0 | 126 (0.16%) |
| Terrain (256), uniform full detail | 0 | 74 (0.035%) |
| Ridged mountains (256), view LOD | 8 | 745 (0.52%) |
| Ridged mountains (256), uniform full detail | 14 | 2,021 (0.51%) |
| Combo CSG (3), either cut | 0 | 0 |

DC folds without LOD too. View LOD multiplies the rate by about 4.5 on smooth
terrain and leaves it unchanged on ridged terrain, where folds are already
everywhere.

### The vertex placement causes them

The temporary experiments below changed only the CPU DC vertex solve and the
quad split. Each was measured with the same probe and then reverted.

| Planet, 100 m, view LOD | Folded | Dihedrals over 120° |
|---|---:|---:|
| Current: QEF, rcond 0.1, fixed diagonal | 1,034 | 7,319 |
| QEF, rcond 0.3 | 166 | 1,637 |
| QEF, rcond 0.6 | 43 | 396 |
| Diagonal chosen per quad, rcond 0.1 | 282 | 2,325 |
| Diagonal chosen per quad, rcond 0.6 | 31 | 365 |
| Mass point, the mean of the crossings, no QEF | 11 | 111 |

| Synthetic scenes, folded (view / uniform) | Terrain | Ridged | Combo |
|---|---:|---:|---:|
| Current | 126 / 74 | 745 / 2,021 | 0 / 0 |
| QEF, rcond 0.6 | 6 / 6 | 118 / 285 | 0 / 0 |
| Diagonal per quad + rcond 0.6 | 6 / 6 | 46 / 99 | 0 / 0 |
| Mass point | 0 / 0 | 1 / 0 | 0 / 0 |

The mass point brings DC to the CMS level, and the ridged scene still holds
2,491–5,903 cells with an ambiguous face, where one vertex stands in for two
sheets. Topology is therefore not the visible problem; placement is.

Terrain crossings in one cell have nearly parallel normals. With `kQefRcond =
0.1` the solver keeps directions whose singular value is only a tenth of the
largest, so slight curvature reads as a crease. The vertex then slides along
that phantom crease to the cell wall, and neighbouring vertices cross over each
other. A coarse cell next to finer ones is twice as wide and fans out to more
neighbours, which is why the transitions fold more. CMS places its feature
points per face loop, inside a fan the loop already bounds, so it does not
fold in the same way.

## Plan

Each step lands with the existing CMS and DC tests passing, CPU/Vulkan mesh
parity (`expectSameMesh`) intact and the shaders' SPIR-V regenerated.

### 1. Measure folds in the tests

Implemented. `tests/mesh_checks.hpp` replaces the two copies of the
unpaired-edge count and adds the fold count. `CmsDualContour` pins a ceiling
per scene and cut on CPU and Vulkan, and checks holes only for closed shapes,
because terrain leaves the volume through its sides. A synthetic flipped quad
and a knife-edge roof fix what the fold count means. Later steps lower the
ceilings.

### 2. Fold-safe vertex placement

- Give DC its own truncation constant, around `kDcQefRcond = 0.5`, in
  `types.hpp` and `cms_common.glsl`. CMS keeps `kQefRcond` for its face
  feature points.
- Choose the quad diagonal per quad. When the four incident cells are
  distinct and each vertex stays in its own cell, the quad projected across
  the edge is a simple counter-clockwise polygon. One of its diagonals then
  always gives two triangles facing along the edge. The owner thread
  decides alone, so this keeps CPU/GPU parity and costs four cross products.
- Gate on combo and box: creases must survive. In the experiments combo
  folded 0 triangles at every setting.

The expected result, from the experiments, is about 31 folds on the planet
view against 11 for CMS. If the remainder still shows, add a per-cell
fallback to the mass point. It must depend only on the cell's own Hermite
data, for example the QEF residual or the distance from the mass point in
cell widths. On the GPU, every quad recomputes the vertices it touches.
Watertightness holds only because every owner gets the same vertex for a
cell, and any rule that looks at the neighbours would break that.

### 3. Coarse cells see their fine faces

At a 2:1 transition the coarse cell solves its QEF from its own 12 edges at
its own stride, while the quads around it come from the finer side's edges.
The view-LOD runs found 1 to 17 coarse cells with no crossings on their own
edges, whose vertex falls back to the cell centre. Read each face shared
with a finer block at the finer stride, the CMS `faceStride` rule, and add
those crossings to the QEF. The cut is global on the CPU and in the 27-entry
neighbour table on the GPU, so every owner still solves the same vertex.
Success is the transition multiplier on smooth terrain falling from about
4.5× toward 1×.

### 4. Make DC the planet default

Run the descent benchmark (`cms_descent --dc`) and the offscreen flight
harness against CMS: preparation time, upload bytes, mesh age and frame
time. Check shading: DC normals are per triangle with crease snapping, so
compare lighting on gullies and erosion channels. Check that materials and
the future biome channel can live on DC vertices: the GPU DC path
writes UV (0, 0) today. Switch the planet default only if all of these hold.

### 5. Manifold DC, deferred

MDC gives a cell one vertex per connected surface component of its corner
signs, instead of one in total, and adds a topology-safe test for collapsing
cells. Schaefer, Ju and Warren describe it in
[Manifold Dual Contouring](https://www.cse.wustl.edu/~taoju/research/dualsimp_tvcg.pdf).
It fixes non-manifold vertices where two sheets share a cell, such as a
gallery wall thinner than a cell, a gully narrower than the local cell size
or two nearby sculpt strokes. It does not by itself prevent folds.

Take it up when one of these holds:

- after step 2, the remaining folds or visible pinches sit in ambiguous
  cells (count them with the same helper);
- thin caves or edits show sheets fused through each other;
- we want to collapse cells beyond the 2:1 cut to save triangles, which is
  where the topology test pays off.

The change would be a component table per corner configuration (256 entries
giving each of the 12 edges a component), vertices keyed by (cell,
component), and the quad looking up the component of its edge in each
incident cell. A fine edge lying inside a coarse face is not one of the
coarse cell's 12 edges, so transitions need a rule for which component it
joins. Step 3's face reading is the natural place to define it.

## Open questions

- Do terrain normals want any QEF sharpness at all, or should planets use
  the mass point and keep the QEF only for sculpted and CSG detail?
- Should the per-cell fallback threshold scale with level, so coarse
  distant cells smooth more?
- Does any visible slit come from something else: the async publication of
  chunks while a neighbour is mid-remesh, or depth precision at range? The
  synchronous probes cannot see either.
