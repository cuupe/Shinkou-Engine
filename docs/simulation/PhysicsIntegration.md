# Shinkou Physics Integration

The engine exposes physics through `shinkou::physics::IPhysicsWorld`. The
public contract is independent of PhysX, so gameplay and the future editor can
inspect and control bodies without including SDK headers.

## Standalone library

Physics is built as the independent `shinkou_physics` static library. The
engine links it as `ShinkouEngine::Physics`, while the physics tests,
benchmarks, and example link the physics library directly. This keeps PhysX,
the deterministic fallback, and the backend factory out of the editor/runtime
library's source compilation boundary.

To build only physics, configure directly from `engine/src/physics`. This
path uses C++17 and the optional SDK detector. It does not fetch editor,
asset, or renderer dependencies. For a single-config MinGW build, run

```powershell
$build = "out/build/physics-release"
cmake -S engine/src/physics -B $build -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release -DSHINKOU_ENABLE_PHYSX=OFF -DSHINKOU_BUILD_BENCHMARKS=ON -DCMAKE_EXE_LINKER_FLAGS=-static
cmake --build $build --parallel 6
ctest --test-dir $build --output-on-failure
foreach ($mode in "--simple","--ccd","--angular-ccd","--islands","--joints","--spring","--spring-collisions","--cloth","--cloth-self","--cloth-ccd","--cloth-layers") {
    & "$build/shinkou_physics_benchmarks.exe" $mode
}
```

In a full engine build the example can also be run with

```text
cmake --build out/build/mingw-debug --target shinkou_physics_example
out/build/mingw-debug/shinkou_physics/shinkou_physics_example.exe
```

It creates a static ground and dynamic box, advances 60 frames, performs a
static-only raycast, drains contact events, and prints the selected backend.
For a deterministic end-to-end PhysX assertion, build and run
`shinkou_physics_real_scene_test`; it stacks four rigid bodies, waits for real
contacts, raycasts the ground, and verifies that a velocity change moves the
top body.

## Rendered rigid-body visualizer

`shinkou_physics_visualizer` is a standalone runtime sample, separate from the
editor UI. It uses the engine's backend-neutral `RenderScene`,
`ForwardRenderer`, and `RenderGraph`; Windows defaults to D3D11 and other
platforms default to Vulkan, with `--dx11`, `--dx12`, `--vulkan`, and `--null`
available for explicit selection. The rigid-body state comes from the public
`IPhysicsWorld` interface. The scene contains a real static platform, a
tilted static collider, ten dynamic boxes with initial linear/angular
velocity, and an in-world status panel whose bars are driven by live
height/contact statistics. The window consumes the engine's SDL3 input stream:
A/D or arrows apply horizontal force, W/S or arrows apply vertical force, Q/E
applies depth force, Space launches the selected body, N spawns a new body,
Tab selects a body, and R resets the dynamic scene.

Build and launch it with:

```text
cmake --build out/build/mingw-debug --target shinkou_physics_visualizer
out/build/mingw-debug/shinkou_physics_visualizer.exe
```

The PhysX-enabled Windows validation build is:

```text
cmake -S . -B out/build/shinkou-msvc-physx -G Ninja \
  -DSHINKOU_PHYSX_ROOT=<path-to-PhysX/physx> \
  -DSHINKOU_ENABLE_SDL3_INPUT=ON
cmake --build out/build/shinkou-msvc-physx --target shinkou_physics_visualizer
out/build/shinkou-msvc-physx/shinkou_physics_visualizer.exe
```

The executable output directory receives the PhysX runtime DLLs and SDL3
input DLL automatically. A separate `--null --frames 240` run is useful for
headless integration checks.

Use `--frames 1` or another finite frame count for a headless-style renderer
smoke test. A normal launch keeps the window open until it is closed. The
visualizer automatically selects PhysX when it was found at configure time;
the current fallback remains visible in the console as `Simple`.

## Backend selection

`EngineConfig::physics.backend` accepts `Auto`, `Simple`, or `PhysX`.

- `Auto` selects PhysX when the SDK was found at configure time and otherwise
  uses the deterministic fallback.
- `Simple` is intended for bootstrap, headless tests, and environments where
  distributing PhysX is not possible.
- `PhysX` keeps the requested backend visible through `backend()` and falls
  back internally if initialization fails; `is_available()` and `last_error()`
  expose the reason.

PhysX is not downloaded automatically. It can be obtained from the official
NVIDIA GitHub repository, but the source tree must be built for the target
platform before Shinkou links it:

```text
git submodule update --init --recursive third_party/PhysX
cd third_party/PhysX/physx
generate_projects.bat       # Windows; select a supported Visual Studio preset
generate_projects.sh        # Linux; select the matching Linux preset
```

Build the checked or release configuration for the target platform, then
configure Shinkou with `-DSHINKOU_PHYSX_ROOT=<path-to-PhysX/physx>` or set
`PHYSX_ROOT`. The detector accepts both a conventional `include/lib` layout
and the official configuration-specific `bin/<platform>/<configuration>`
layout. It also accepts the source tree root when `physx/include` is present.
Each platform must use its own PhysX artifacts; Windows `.lib/.dll` files are
never reused on Linux, macOS, or another target.

PhysXExtensions enables the SDK worker dispatcher, native joints and the
SDK mass properties helper. A core-only build runs tasks synchronously and
computes the center of mass and principal inertia of compound solids in the
adapter. Creating a native joint without Extensions returns
`InvalidJointId` and records a diagnostic in `last_error()`.
Primitive shapes work without PhysXCooking.
When the SDK is absent, the deterministic cross-platform `Simple` backend
implements the same public interface.

On MSVC, configure **the PhysX SDK itself** with
`-DPX_FLOAT_POINT_PRECISE_MATH=ON` and rebuild the SDK libraries. The local
PhysX 5.11.0 CPU Release build with MSVC 19.51 and `/fp:fast` produced a
nonfinite pose after a zero-angular-speed CCD impact. Rebuilding the same
SDK with precise floating point passed the thin-wall and stacking tests.
The adapter checks active poses after CCD steps. On failure it discards
pending events, marks the world unavailable and reports the body ID in
`last_error()`. Recreate that world with a validated SDK.

## Simulation contract

`BodyDesc` supports static, dynamic, and kinematic rigid actors. A body can
contain Box, Sphere, Capsule, Plane, ConvexMesh, or TriangleMesh shapes, each
with a material and collision layer/mask. Capsules extend along local Y.
Their half-height excludes the caps and zero half-height gives a sphere.
The previous Shinkou PhysX adapter interpreted capsules along X. Remove any
X-to-Y correction previously supplied by the caller. The default shape
filter inherits the body filter. Explicit filters intersect their layer and mask with the body's
corresponding bits. Both masks must accept the other shape's layer for contact.

The world provides fixed-step accumulation by default (`1/60`, at most eight
substeps), explicit transforms and velocities, force/torque application,
kinematic targets, filtered raycasts, reusable body-id enumeration, and
contact events (`Begin`, `Persist`, `End`). Both backends accumulate in double
precision and allow two float epsilons times the step duration for rounding.
Passing the rounded product of step size and maximum steps consumes the full
step budget. Listeners may unsubscribe or drain the event queue during delivery.
Events are opt-in. Set `enableContactEvents` and drain after each `step()`,
before the next call resets the queue. Reuse the output vector to avoid
repeated allocations. `collectContactPoints=false` preserves shape indices
and phases while leaving point, normal, separation and impulse at zero.
The per-call event budget covers all substeps. Overflow drops reports and
can interrupt phase tracking. Solving continues even at zero capacity.

The PhysX adapter owns Foundation, Physics, CPU Dispatcher, Scene, actor and
callback lifetime in a private implementation. PhysX 5.x immediate cooking
functions are used for runtime convex/triangle mesh creation when the
Cooking library is present. PhysX types do not cross the public ABI. Scene
stepping remains synchronous at the engine boundary, while PhysX performs
broadphase/narrowphase/solver work on its configured dispatcher. The
explicit PhysX wrapper forwards listeners and drains to Simple during fallback.

## Angular dynamics

`BodyState::position` is the actor origin. `centerOfMass`, `linearVelocity`
at that center, `angularVelocity` in radians per second and `angularMomentum`
about that center are in world space. Recompile clients after changing the
public state and interface headers. Use `add_torque` for a torque integrated
over a step. Use `add_impulse_at_point(body, impulse, worldPoint)` for an
instantaneous change in momentum. The angular change is
`cross(worldPoint - centerOfMass, impulse)`. A point impulse through the
center produces no spin.

Simple distributes the body's mass over its simulated solids at equal
density. It rotates each inertia tensor into the actor frame and uses the
parallel axis theorem for offsets. Overlapping solids contribute separately.
Query proxies carry no mass. A free body integrates world angular momentum
and advances orientation with an implicit midpoint solve in the body frame.
Principal-axis motion uses a direct rotation. The actor origin follows its
offset from the moving center. Damping, off-center impulses, torques,
constraints and speed caps can change angular momentum. The midpoint path
subdivides a step up to 64 times. If an extreme step exceeds the nonlinear
solver's residual tolerance, it preserves that substep's orientation to
avoid adding energy. Use short steps to maintain phase accuracy.
PhysX uses gyroscopic forces and reads momentum from the mass frame.

## Rigid-body joints

Use `JointDesc` with the same world that created the endpoints. An
`InvalidBodyId` at one end denotes a world frame. At least one end must
be an enabled dynamic body that can respond to impulses. Each local frame
is relative to its actor origin. In this example the first frame is fixed
in world space and the pivot is on the upper edge of a one-unit box.

```cpp
using namespace shinkou::physics;
PhysicsWorldConfig config;
config.simpleGroundPlane = false;
auto world = create_physics_world(config);
BodyDesc box;
box.position = {0, 1.5f, 0};
JointDesc drive;
drive.type = JointType::Hinge;
drive.bodyB = world->create_body(box);
drive.localAnchorA = {0, 2, 0};
drive.localAnchorB = {0, .5f, 0};
drive.enableLimit = drive.enableMotor = true;
drive.lowerLimit = -.35f;
drive.upperLimit = .35f;
drive.motorSpeed = 1.f;
drive.maxMotorTorque = 3.f;
const auto joint = world->create_joint(drive);
if (world->is_joint_valid(joint)) {
    world->step(config.fixedTimeStep);
    world->destroy_joint(joint);
}
```

| Type | Constrained motion |
| --- | --- |
| `Fixed` | Keeps both anchor positions and frame orientations coincident. |
| `Ball` | Keeps anchor positions coincident and permits free rotation. |
| `Hinge` | Aligns the frame X axes and permits twist from A to B. Optional limits satisfy −π < lower < upper < π in radians. The motor targets radians per second with a positive torque cap. |
| `Distance` | Keeps anchor distance within the inclusive nonnegative range `[minDistance, maxDistance]`. Equal limits give a fixed length. Zero length coincides with a ball joint. |

Connected bodies skip mutual contacts by default. Set `collideConnected`
to allow them, subject to the existing collision filters. Removing a body
retires its joints. Check `statistics().jointCount` for the active count.
Simple projects drive impulses through both anchor and swing constraints
and limits the accumulated motor impulse to torque times step duration.
For long chains or large mass ratios, try a smaller time step or increase
the solver iterations. Avoid angular travel approaching a half-turn per step
when using limits. Each solve uses the current relative orientation.

## Continuous collision detection

Enable `BodyDesc::continuousCollision` on fast dynamic actors, or set the
`continuousCollision` property on a rigid-body component. The default is
off. `PhysicsWorldConfig::maxCcdPasses` defaults to 4 and is capped at 16.
Set it to zero at world creation to disable sweeps globally, including the
PhysX scene's CCD stage. PhysX uses its scene, body and filter flags together
and retains discrete contacts. CCD works with contact reporting disabled.

```cpp
using namespace shinkou::physics;
PhysicsWorldConfig config;
config.simpleGroundPlane = false;
config.workerThreads = 4;
auto world = create_physics_world(config);
BodyDesc projectile;
projectile.position = {-4, 1, 0};
projectile.velocity = {480, 0, 0};
projectile.shapes = {ShapeDesc::sphere(.05f)};
projectile.continuousCollision = true;
auto id = world->create_body(projectile);
```

Simple finds the first impact in relative motion. For pure translation,
box pairs intersect swept separating axis intervals. Rounded pairs test
the faces, edges and corners of the Minkowski sum. A time-ordered queue
invalidates obsolete predictions when
an impulse changes either trajectory. The affected bodies are swept again
for the remaining time, including other shapes on the same actor. An actor
that exhausts its impact budget stops advancing for the rest of the substep.
Independent projectiles retain their own budgets. The event stream merges
repeated hits and discrete contacts for the same shape pair in each substep.
`lastCcdTests`, `lastCcdHits` and `lastCcdClamps` describe the last Simple
substep.

### Rotating shapes

The same CCD switch covers rotation. Simple expands swept bounds around
each center of mass, including the orbital radius of offset shapes. Either
body may own the switch. Both trajectories participate. A centered sphere
spinning in place needs no angular expansion. Principal-axis motion retains
the signed turn even across complete revolutions. For a precessing body
the sweep follows the short arcs produced by the free-top integrator.
Each interval uses double-precision separation and bounds on closing speed
and curvature. A rotating face can enter, separate and re-enter in one step.
The solver takes the leading inward witness, averaging simultaneous ties,
applies the impulse at impact and integrates the remaining time with the new
angular momentum. A symmetric translating face uses its patch centroid.

`lastAngularCcdTests` and `lastAngularCcdHits` count the angular subset of
Simple sweeps and impacts. Each interval has a bounded search of 192 plus
32 iterations per radian of combined rotation, with at most 4096 extra
iterations. `lastAngularCcdUnresolved` counts intervals that exhausted this
budget or lost numerical progress. Simple leaves those intervals to discrete
contact detection and can miss a transient crossing. Reduce the fixed step
when this count or the impact clamp count is nonzero. Teleports, kinematic
target changes and mesh simulation have no angular sweep.

PhysX combines its linear CCD and CCD friction flags with speculative CCD.
The adapter accounts for orbital motion of offset primitives and checks
separated speculative contacts against the pre-step velocities of tracked
rotating bodies. It verifies a primitive pair when both bodies have CCD or
the other body is static. On a verified entry it uses the predicted contact
point and normal. A verified miss suppresses the speculative constraint.
Unresolved searches, unknown dynamic trajectories and meshes keep native
SDK contacts. This prediction can differ from Simple's impact time when
forces, joints or earlier impacts change the trajectory within a step.

## Simple rigid bodies

The fallback tests all enabled box, sphere, capsule and static plane shapes,
including local poses. Rotated boxes use separating axes. Capsule queries
intersect the cylinder and round ends. Mesh **queries** use an oriented
bounding box cached at creation. Use PhysX with cooking for mesh collisions.
Simple resolves contact velocity at each witness using both linear velocity
and angular velocity crossed with its lever arm. Each impulse affects
translation and rotation. Penetration correction remains separate.
The contact skin is 0.0001 world units. Each shape pair emits at most one
contact report per substep, with a representative point and the summed
impulse. This preserves the existing event budget for wide patches.

`PhysicsWorldConfig::simpleGroundPlane` defaults to true for compatibility
with the original single-box demo. Set it to false for explicit floors,
negative heights or layer-filtered levels. This implicit floor supports only
single simulated boxes and has no body ID, ray hits or contact events. For
a CCD-enabled box it participates in the same time-ordered sweep as an
explicit floor and uses the material of the box.

Simulation and queries share a median-split AABB tree. An integrated step
refits the tree bottom-up and rebuilds it after topology changes or when
the sum of finite internal spans doubles. Teleports update the leaf and
ancestors immediately. Between creation or destruction and the next step,
queries use a linear bounds scan. The solver processes candidates in
creation order, updates both moved bounds and repeats the search for later
candidates if the first body moved. Small persistent loads within one
gravity step plus the contact skin are projected in their island instead.
Small worlds and repeated corrections
use a direct scan of the remaining bodies. Fully overlapping scenes can
still require all pairs. Contact phases are keyed by both body and shape IDs.
Destruction retires active pairs without synthesizing an End callback.

`shinkou_simple_physics_tests` compares one positional pass and ordered phases with an
exhaustive reference across 50 arrangements of 113 bodies. The `--simple`
benchmark measures 30 steps after five warmups with 4096 shuffled boxes,
including 256 dynamic bodies in the mostly static case and 2048 persistent
pairs in the contact case. The 256 subsequent raycasts are timed separately.

## Contact solving and parallel islands

Both backends accept `positionIterations` and `velocityIterations` (defaults
8 and 4, range 1–64). PhysX uses its temporal Gauss-Seidel solver (TGS)
and the SDK's default persistent contact manifolds (PCM).
Simple keeps up to four points per shape pair. Face contacts use clipped
polygons. The next step matches local witnesses on both bodies one-to-one.
It scales normal and tangential impulses by the step ratio and projects
friction onto the new tangent plane. Reuse requires a normal dot product of
at least 0.995 and a step ratio from 0.5 through 2. Teleports, explicit
velocity writes, swept impacts and a single velocity iteration disable reuse.
`lastManifoldPoints` counts generated points and `lastReusedPoints` counts
matched cache entries in the last Simple substep, even with events disabled.
The iterative solver rejects a warm start that would add kinetic energy.

For aligned, non-spinning boxes with a sufficiently wide rectangular
overlap, Simple stores the face extents, lever arms and center of pressure.
Four bilinear weights reconstruct the corner impulses and their moment.
A bound on displacement at both bodies certifies all four cache matches
together. Small patches, clipped faces, rotation and partial matches use
individual witnesses. An island that needs the iterative solver expands
the rectangle in a per-worker buffer, including its previous impulses.
`lastCompactManifolds` counts rectangles still compact at the end of the
substep. Each still contributes four points to `lastManifoldPoints`.

Restitution is suppressed below 0.5 world units per second. For vertical
stacks, Simple distributes pressure across each patch to balance both load
and moment while respecting the friction cone. If the center of pressure
falls outside the patch, a side impact occurs or the load cannot balance,
the island uses projected Gauss-Seidel iterations. The final position pass
propagates support upward from fixed geometry.

Simple unions movable bodies connected by contacts or joints. Static and kinematic
anchors remain read-only, so many towers on one floor can run concurrently.
The standalone archive includes the engine job runtime. A world creates its
worker pool lazily for multiple islands with at least 128 constraints.
`workerThreads=1` forces serial execution. Zero selects at most eight lanes
including the caller. Explicit requests are capped at 64. Within each island the order is independent of worker
scheduling. The caller joins workers before updating bounds, event impulses
and awake counters. `lastIslandCount` counts solving groups and
`lastIslandTasks` counts scheduled lanes including the caller. A single
connected pile is solved on one lane.

`shinkou_physics_solver_tests` checks 1200-step towers, multiple supports,
adjacent stacks, falling stacks, floor removal, thin walls and ricochets.
It compares 67 islands on one and four lanes for 200 frames including body
removal and compaction. `shinkou_simple_sweep_tests` checks the geometry
independently, including grazing, local rotations and relative trajectories.
`shinkou_simple_angular_sweep_tests` compares analytic hits and sampled
trajectories. `shinkou_physics_rotation_tests` covers pure spin, precession,
offset compounds, momentum transfer, filters and the impact budget.
`shinkou_simple_manifold_tests` checks generated witnesses.
`shinkou_physics_dynamics_tests` covers compound inertia and angular motion.
`shinkou_physics_constraint_tests` covers cache lifetime, staggered supports,
off-axis impacts, joint limits, motors and mixed contact/joint islands.

## Spring rig projection

`SpringRig` advances local rigid bodies at 60 Hz. Each step retains five joint
passes and two collision sweeps. After joints are added, the first step groups
independent constraints by their dependencies. A joint always runs after the
previous joint on either body. On SSE2 targets, four disjoint joints can share
one projection kernel. Remaining joints and targets without SSE2 use scalar
projection. Both paths use the same limits, square roots and angular functions.
The packed data is cached per rig until its joint list changes. Both limit
blocks start on 16-byte boundaries. Their flags follow the lane data. Each
sweep entry occupies 32 bytes and holds a zero-based body slot, filter and
bounds. Contact projection still updates later candidates in sweep order.
The sweep keeps Y for upright rigs and switches to X or Z for layouts over
twice as wide as tall. Equal bounds use body slot order. Projections that
move later entries invalidate early exit through the last moved entry.
Different sweep orders can change the pose of densely interacting chains.
The rig accepts one centered primitive per body and approximates boxes
with inscribed capsules. After the engine's near-zero mass fallback to 1,
the rig applies a minimum mass of 0.001 for both integration and projection.
The `--spring-collisions` benchmark covers
both vertical and horizontal arrangements of 2048 capsules.

To measure the solver without character assets, configure an engine Release
build with `SHINKOU_BUILD_BENCHMARKS=ON` and `SHINKOU_BUILD_TESTS=ON`. From
PowerShell, with `$build` set to the build directory, run

```powershell
cmake --build $build --target shinkou_physics_world_tests shinkou_physics_benchmarks
ctest --test-dir $build -R '^shinkou_physics_world_tests$' --output-on-failure
& "$build/shinkou_physics_benchmarks.exe" --spring
```

The test compares mixed joint limits and topology changes with isolated scalar
chains. The benchmark measures 480 steps after 30 warmup steps on 257 six-link
chains. Collision masks are disabled to isolate joint work. Compare the checksum
and the time per step across builds on the same machine. Use the
[locomotion replay](../examples/Locomotion.md) to measure contacts, skinning
and rendering together.

## Cloth contacts

`ClothSurface` groups collision candidates in blocks of 16 nodes. Binding
can spatially reorder the collision indices of scattered meshes. Vertex
storage and edge order stay unchanged. The block bounds expand on each
projection. More than 16 capsules use a hierarchy of consecutive ranges
so each particle sees the original capsule order. Only nodes with residual
penetration enter the extra passes. A fully overlapping input can still
require every node/capsule pair. The `--cloth` benchmark uses 8192 nodes,
24,192 edges and 2, 8 or 128 moving and static capsules. Check contact counts,
residual pairs and the position checksum alongside time per step.

Call `ClothSurface::set_self_collision_enabled(true, passes)` to add one to
three passes of double-sided vertex/triangle contacts. The default is off.
MMD exposes `MotionPlayer::set_cloth_self_collision_enabled(true)` alongside
its existing cloth switch. The spatial hash stores each point once per pass.
The one-ring exclusion keeps structural neighbours together. Barycentric
weights interpolate face thickness and distribute correction by mobility.
Pins remain fixed. Capsule projection follows self-contact in every pass.
`selfCandidates`, `selfContacts` and `selfDepth` count narrow-phase tests,
corrections and the deepest corrected overlap. These are discrete contacts.
Fast motion can cross the surface between samples. Very dense folds can
still require testing every vertex against every face.

For long, narrow triangles, also enable
`ClothSurface::set_self_edge_collision_enabled(true)` or call
`player.set_cloth_self_collision_enabled(true, true)` in MMD. Each unique
edge enters the hash by midpoint, with a separate scan for unusually long
edges. Interior crossings use the closest points on each segment, including
the middle of overlapping parallel spans. `selfEdgeCandidates`,
`selfEdgeContacts` and `selfEdgeDepth` track this extra pass independently.
Both self-contact switches default to off.

### Continuous cloth contacts

Call `cloth.set_continuous_collision_enabled(true)` to sweep cloth nodes
against moving capsules. Enable self-contact for vertex-face sweeps, then
enable edge self-contact for edge-edge sweeps. All are opt-in. In MMD, call
`player.set_cloth_continuous_collision_enabled(true)` and optionally
`player.set_cloth_self_collision_enabled(true, true)`. See
[MMD Live](../examples/MmdLive.md) for the player counters.

Keep capsule order stable between calls. A count change resets their motion
history, so that call treats current capsules as stationary. Reset or rebind
after a discontinuous pose change. A zero-duration solve can prime a pose.
The solver bounds each swept trajectory and advances a separating plane in
relative double precision, with a maximum of 48 iterations per candidate.
It distributes corrections by mobility and interpolation weights. Pinned
nodes stay fixed. `ccdCandidates`, `ccdCapsuleContacts`, `ccdFaceContacts`
and `ccdEdgeContacts` report continuous tests and corrections. `ccdFirstTime`
is the earliest normalized correction time over the solve, defaulting to 1.

Sweeps interpolate endpoints linearly within a substep. For variable
thickness the time search uses the smallest feature radii and the response
interpolates thickness at the contact. Rapid curved motion, strong thickness
variation or simultaneous dense folds may still leave overlaps. Use shorter
steps for those cases.

### Compressed layers

Enable extra contact passes for tight folds or cloth trapped between moving
capsules. Each collision mode remains independently selectable.

```cpp
cloth.set_self_collision_enabled(true);
cloth.set_self_edge_collision_enabled(true);
cloth.set_continuous_collision_enabled(true);
cloth.set_contact_refinement_enabled(true, 32, 1.e-4f);
```

The MMD equivalent is `player.set_cloth_contact_refinement_enabled(true, 32)`.
Refinement defaults to off. Zero passes measures the original solution.
The default budget when enabled is 24 passes, capped at 64. The absolute tolerance
is the travel parameter times the relative tolerance (default 0.0001).
The solver gathers simultaneous contacts before projecting dense layers,
preserves pinned vertices and keeps swept contacts on their original side.
It alternates forward and reverse projections in batches of up to four,
then measures the actual geometry again. If a batch fails to improve the
maximum depth or break a tie by reducing violations, it tries the midpoint
and otherwise restores the previous pose.

Read `cloth.report().layers` or `player.physics_stats().clothLayers` after a
solve. When `measured` is true, `initialDepth` and `depth` describe the maximum
remaining penetration including thickness before and after extra passes in
the final substep. `capsulePairs`, `facePairs`, `edgePairs` and `sweepPairs`
count violations above tolerance. A geometric pair can also violate its
swept constraint. `converged()` checks the measured depth. `passes` records
work done. `stalled` signals that further projection and the midpoint trial
both failed. A gap narrower than the required thickness can remain infeasible
even at the largest budget. Repeated contact searches can dominate frame
time in dense folds. Use measurement mode to choose a budget per garment.

## PhysX verification on Windows

The following commands use a Visual Studio x64 developer shell with Ninja.
The SDK build outputs stay under the project build directory.

```powershell
$sdk = "out/build/physics-px/sdk-precise"
$dist = "out/build/physics-px/precise"
$build = "out/build/physics-px/validated"
cmake -G Ninja -S third_party/PhysX/physx -B $sdk -DPX_GENERATE_GPU_PROJECTS=OFF -DCMAKE_BUILD_TYPE=release "-DPX_OUTPUT_LIB_DIR=$dist/lib" "-DPX_OUTPUT_BIN_DIR=$dist/bin" "-DPX_OUTPUT_DLL_DIR=$dist/bin" -DNV_USE_STATIC_WINCRT=OFF -DPX_FLOAT_POINT_PRECISE_MATH=ON
cmake --build $sdk --target PhysX PhysXExtensions PhysXCooking --parallel 6
cmake -G Ninja -S engine/src/physics -B $build -DCMAKE_BUILD_TYPE=Release "-DSHINKOU_PHYSX_ROOT=$dist" -DPHYSX_INCLUDE_DIR=third_party/PhysX/physx/include -DSHINKOU_BUILD_TESTS=ON
cmake --build $build --parallel 6
ctest --test-dir $build --output-on-failure
& "$build/shinkou_physics_real_scene_test.exe"
```

Check for the real PhysX backend, the stack, projectile and rotating
shape reports. The no-SDK build exercises fallback delivery and cannot establish
SDK behavior. For core-only verification, use a separate engine build
directory with `-DPHYSX_EXTENSIONS_LIBRARY:FILEPATH=OFF` and
`-DPHYSX_COOKING_LIBRARY:FILEPATH=OFF`.

## Compact manifolds, rotating bodies and compressed cloth measurements

These CPU measurements use Windows, MinGW GCC 15.2 Release, static linking
and logical processors 2, 4, 6 and 8. The table compares the previous
four-point solver with this revision. Each value is the median of five runs
in milliseconds per step, alternating the order of the two executables.
The stack benchmark takes the median of 90 steps after 20 warmups. The
machine was shared with other builds. Small differences can reflect that
load. All 55 pairs of benchmark reports matched on the original non-timing
fields, including checksums, contact counts, stopped shots and joint errors.

| Simple workload | Lanes | Before | After | Time saved |
| --- | ---: | ---: | ---: | ---: |
| 256 stacks of 16 boxes | 1 | 1.7373 | 1.1226 | 35.4% |
| Same stacks | 4 | 1.6757 | 1.1143 | 33.5% |
| Alternating lateral forces at the top | 1 | 1.8061 | 1.1059 | 38.8% |
| Same alternating forces | 4 | 1.6907 | 1.1130 | 34.2% |
| 4096 moving boxes | Auto | 0.5819 | 0.5341 | 8.2% |
| 256 moving boxes among 4096 | Auto | 0.1797 | 0.1836 | −2.2% |

All four stack runs retained 4096 compact rectangles and reused all 16,384
witnesses in the final step. The mostly static case took 0.0039 ms longer
in this sample. These measurements include the whole step. They do not
isolate the cost of a single contact.

`--angular-ccd` resets 256 rods to rotate 90 degrees per step. Both endpoint
poses miss the pins. The median step time rose from 0.0405 ms with discrete
contacts to 0.4279 ms with CCD (60 steps after 10 warmups, five runs).
The discrete step intercepted zero rods. CCD intercepted all 128 crossing
rods with zero false hits on the 128 near misses. The last step used 384
angular pair tests including rechecks, with no unresolved intervals or
budget clamps. Separately, the real PhysX 5.11 CPU scene on MSVC measured
minimum final clearances of 0.000683 and 0.042157 world units in its
90-degree and 270-degree rotation cases.

`--cloth-layers` replays 256 stacks of five triangles with 3840 nodes total.
The bottom triangles are pinned. Adjacent layers start 0.005 apart and need
0.02 clearance. The tolerance is 0.0001. Timings are medians of five runs
of 30 solves after five warmups, with trajectory reset outside the timer.

| Extra pass budget | Passes used | ms/solve | Max residual | Face pairs above tolerance | Min signed gap |
| --- | ---: | ---: | ---: | ---: | ---: |
| Off | 0 | 0.480 | Unmeasured | Unmeasured | −0.024152 |
| Measure only | 0 | 0.883 | 0.0147163 | 6416 | −0.024152 |
| 12 | 12 | 2.462 | 0.0007432 | 4608 | 0.019257 |
| 24 (enabled default) | 20 | 3.569 | 0.0000985 | 0 | 0.019902 |
| 32 | 20 | 3.494 | 0.0000985 | 0 | 0.019902 |

The signed gap independently checks layer order. A negative value indicates
a reversal. The enabled default reduced the measured peak residual by 99.33%
and preserved layer order in this workload. A single separated layer with
the same node count used no extra passes (0.094 ms off, 0.089 ms enabled).
The opposed-capsule regression leaves 0.01 clearance for thickness 0.02.
It reports a 0.005 residual and stalls at the midpoint.

## Earlier angular contacts, joints and continuous cloth measurements

Windows, MinGW GCC 15.2, Release with static linking, logical processors
2, 4, 6 and 8. Values are milliseconds per step, median of five runs.
Rigid-body samples measure 90 steps after 20 warmups and report the median.
Cloth samples average 60 solves after 10 warmups. Resetting the trajectory
and checking results take place outside the timed region. The two runs
show sensitivity to concurrent compilation on this machine.

| Workload | Configurations | During builds | After builds | Checks |
| --- | --- | ---: | ---: | --- |
| 256 stacks of 16 boxes | 1 / 4 lanes | 2.597 / 2.537 | 1.707 / 1.652 | All 16,384 points matched on the last step |
| Same stacks, alternating top forces | 1 / 4 lanes | 2.519 / 2.484 | 1.769 / 1.637 | Same final checksum and 256 islands |
| 256 chains, each with a driven hinge and three ball joints | 1 / 4 lanes | 3.476 / 1.733 | 2.475 / 1.095 | Same checksum, worst anchor error 0.001121 |
| 512 spheres, 480 units/s, 0.02-thick wall | discrete / CCD | 0.044 / 0.701 | 0.031 / 0.460 | 0 / 512 stopped |
| 4,096 cloth nodes and eight moving capsules | discrete / CCD | 0.143 / 0.450 | 0.102 / 0.307 | 512 corrections, signed gap −0.5 to +0.015 |
| 6,144 nodes, vertex-face crossings | discrete / CCD | 0.473 / 1.398 | 0.331 / 0.910 | 3,072 corrections, signed gap −0.5 to +0.02 |
| 6,144 nodes, edge-edge crossings | discrete / CCD | 0.894 / 2.364 | 0.618 / 1.535 | 1,024 corrections, signed gap −0.5 to +0.02 |

The chain benchmark measures every pivot after every step. Four lanes
reduced the time by about 56% in the quieter run. The stack benchmark
shows a smaller gain. Its four-point patches and angular state cost more
than the earlier single-point solver below. These separate snapshots are
useful for capacity planning, with no controlled hardware isolation.
The cloth crossings start and end clear in the discrete samples. The first
continuous correction occurred at normalized time 0.485 for capsules and
0.48 for both self-contact workloads.

On the MSVC PhysX 5.11 CPU build with precise math and Extensions, the
off-center impact's total angular momentum differed by 0.0023% from the
initial value including orbital momentum. The free asymmetric rotor's
relative angular momentum change was 0.258% over 240 steps. Maximum pivot
error was 0.00000166 world units and the driven hinge stopped at 0.350001
radians with a 0.35 limit.

## Earlier solver and self-contact measurements before angular contacts

Windows MinGW GCC 15.2 Release, static linking, logical processors 2, 4, 6
and 8. Each entry is the median of five runs, in milliseconds per step.
The first set ran alongside other C++ builds. The second set ran after
those builds finished. The rigid-body workloads use the median of 90 whole steps
after 20 warmups. Applying test forces and resetting the shots are outside
the timer. Cloth uses the mean of 60 steps after 10 warmups.

| Workload | Configurations | During builds | After builds | Result |
| --- | --- | ---: | ---: | --- |
| 256 stacks of 16 boxes, common floor | 1 / 4 lanes | 1.238 / 1.365 | 0.925 / 0.931 | Same checksum, no gain at rest |
| Same stacks, alternating top forces | 1 / 4 lanes | 1.991 / 1.595 | 1.486 / 1.055 | Same checksum, 19.9% and 29.0% less time |
| 512 spheres, 480 units/s, wall thickness 0.02 | discrete / CCD | 0.044 / 0.495 | 0.029 / 0.347 | 0 / 512 stopped on the incident side |
| Folded cloth, 8192 nodes, 16002 triangles | off / vertex-face | 0.184 / 3.600 | 0.124 / 2.485 | Interior gap 0.002 / 0.008 |
| 1024 edge crossings, 6144 nodes | vertex-face / both | 0.223 / 0.883 | 0.165 / 0.657 | Minimum midpoint gap 0.01 / 0.04 |

The folded workload tested about 31377 point-face candidates per step.
The crossing workload tested 9216 edge pairs and corrected 1024. All three
new benchmark modes exercise real geometry and report diagnostics alongside
the timings. The numerical tests also cover pinned vertices, winding,
parallel edges, degeneracies, mass variation and 1399 glancing impact angles.

With MSVC and the precise PhysX 5.11 CPU SDK, both full and core-only builds
kept a 16-box tower upright. Over the final four seconds of ten, maximum
height error was 0.00847 and lateral drift was 0.00935 world units. Final
speed was zero. The 480-unit/s sphere, capsule and box all stopped with
their centers at approximately x = -0.06 against a 0.02-thick wall.

Higher stability costs active simulation time. In two runs of the 4096-body
PhysX dense test with one warmup and 120 measured frames, the previous PGS
4/1 settings measured 7.43–7.56 ms at P50. TGS 8/4 measured 10.10–10.32 ms.
TGS reached sleep for all bodies by the end while PGS still had 4096 active.
Subsequent sleeping-frame timings therefore measure different workloads.

## Earlier CPU measurements before islands and CCD

Both snapshots used the same benchmark source and MinGW GCC 15.2 with
`-std=c++17 -O3 -DNDEBUG -static` on Windows. The baseline includes the
existing batched spring joint solver. Each executable ran on logical
processor 4, alternating the order of the two builds over five rounds.
The table gives the median of five reported times in milliseconds per step.
Simple reports a median step within each run. The rig and cloth workloads
report the mean time for all measured steps in a run.

| Workload | Before | After |
| --- | ---: | ---: |
| Simple, 4096 moving boxes | 47.677 | 0.549 |
| Simple, 3840 static and 256 moving | 14.799 | 0.184 |
| Simple, 2048 touching pairs with event drain | 51.834 | 0.699 |
| SpringRig, 1542 joints with contacts disabled | 0.639 | 0.548 |
| SpringRig, 2048 capsules in a vertical curtain | 0.421 | 0.376 |
| SpringRig, 2048 capsules in a horizontal sheet | 5.277 | 0.304 |
| ClothSurface, 8192 nodes with 2 capsules | 0.563 | 0.527 |
| ClothSurface, 8192 nodes with 8 capsules | 1.046 | 0.661 |
| ClothSurface, 8192 nodes with 128 capsules | 9.069 | 1.043 |

The moving-box ray batch averaged 192.655 and 0.214 microseconds per ray
respectively (median across runs). Reported checksums, hits, contacts and
residual counts matched in all paired runs. The 8- and 128-capsule cases
each retained three residual pairs summed over 180 steps. Other builds
were active on the machine. For example, the updated moving-box run
medians ranged from 0.509 to 1.126 ms. These are synthetic CPU workloads.

Separately, MSVC Release with PhysX 5.11 CPU and 4096 dense bodies measured
5.665 to 5.465 ms at P50 and 7.539 to 7.613 ms at P95, with the same
13090.690 checksum. Median creation time rose from 6.073 to 6.514 ms.
Five alternating trials of `shinkou_physics_dense_performance --bodies 4096
--warmup 100 --frames 180` showed no consistent overall improvement there.

## Current boundary

The PhysX adapter covers rigid bodies, joints and scene queries.
`ClothSurface` and `SpringRig` run in the engine independently of the SDK.
Character controllers, articulations, vehicles, particles and GPU dynamics
remain outside `IPhysicsWorld`.
