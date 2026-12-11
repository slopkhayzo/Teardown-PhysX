"""Generate src/td/addresses_<build>.inc from the decrypted teardown.exe.

usage: python tools/gen_addresses.py [--binary research/re/bin/teardown_<GAME_VERSION>_unpacked.exe]

Every code entry records its RVA and the first 16 bytes found there. At run time the plugin hooks a function only
when the live bytes match, so another game build (or code that is still encrypted) disables the hook instead of
corrupting it. Data entries carry no bytes. Names and addresses come from research/docs/re-notes.md.

The RVAs below are for GAME_VERSION. re-notes.md and many comments in src/ cite Teardown 2.1.0 addresses
(0x14xxxxxxx); tools/port_addresses.py maps them, and moves this table to the next game build.
"""
import argparse, hashlib, os

import pefile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '..'))
GAME_VERSION = '2.3.0.20261208'  # Teardown 2.3.0 (2026-12-08): Steam build 27227031, teardown.exe sha256
#                                  ccbe2b7d..., PE timestamp 0x6b17ca11 (2.2.0.20261118: build 26758720, 0x6afda5ed)

# (name, rva, kind, timed-event label or '')   kind: 'code' or 'data'
ENTRIES = [
    # frame / tick
    ('FrameDriver',          0x0afa40, 'code', 'frame'),
    ('FrameUpdate',          0x072d10, 'code', 'frame_update'),
    ('GameTick',             0x07d4f0, 'code', 'tick'),
    ('SceneUpdate',          0x0fb8a0, 'code', 'scene_update'),
    ('ScriptsUpdate',        0x4c1e00, 'code', 'scripts_update'),
    ('StateSwitch',          0x07acf0, 'code', ''),
    ('ProfilerAdd',          0x471eb0, 'code', ''),
    # physics
    ('PhysicsUpdate',        0x0ba700, 'code', 'physics_update'),
    ('PhysicsCollide',       0x0bced0, 'code', 'physics_collide'),
    ('JobBroadPhase',        0x0b5f50, 'code', 'job_broadphase'),
    ('JobNearPhaseCollect',  0x0b6170, 'code', 'job_nearphase_collect'),
    ('JobNearPhaseAdd',      0x0b6150, 'code', 'job_nearphase_add'),
    ('JobSolver',            0x611070, 'code', 'job_solver'),
    ('JobShapeInterp',       0x0deb40, 'code', 'job_shape_interp'),
    # destruction / split
    ('MakeHoleCore',         0x147f30, 'code', 'makehole_core'),
    ('DestrGather',          0x149530, 'code', 'destr_gather'),
    ('BreakageDriver',       0x14d000, 'code', 'breakage_driver'),
    ('DestrCarve',           0x149f50, 'code', 'destr_carve'),
    ('DestrFinish',          0x14a3d0, 'code', 'destr_finish_split'),
    ('DestrMTUpdate',        0x1464e0, 'code', 'destr_mt_update'),
    ('Destr_b060',           0x14b230, 'code', 'destr_b060'),
    ('Destr_53a0',           0x145560, 'code', 'destr_53a0'),
    ('Destr_c100',           0x14c2d0, 'code', 'destr_c100'),
    ('Destr_de30',           0x14e000, 'code', 'destr_de30'),
    ('BreakIslands',         0x14e640, 'code', 'break_islands'),
    ('BreakIslandsMT',       0x14e8e0, 'code', 'break_islands_mt'),
    ('JobBreakage',          0x146020, 'code', 'job_breakage'),
    ('JobCclRelabel',        0x69bc60, 'code', 'job_ccl_relabel'),
    ('VoxBoundsScan',        0x115290, 'code', 'vox_bounds_scan'),
    ('VoxWholeA',            0x10ec20, 'code', 'vox_whole_a'),
    ('VoxWholeB',            0x10f3e0, 'code', 'vox_whole_b'),
    ('VoxRegionUpdate',      0x1156c0, 'code', 'vox_region_update'),
    ('VoxRegionFinish',      0x115940, 'code', 'vox_region_finish'),
    ('VoxRegionCcl',         0x69f5c0, 'code', 'vox_region_ccl'),
    ('VoxFullRelabel',       0x69f450, 'code', 'vox_full_relabel'),
    # inside DestrFinish (0x13a200): islands -> new bodies
    ('SplitBodyCheck',       0x02fbf0, 'code', 'split_body_check'),
    ('SplitPerBody',         0x148780, 'code', 'split_per_body'),
    # inside SplitPerBody: shape-level connectivity of multi-shape bodies (flood fill over touching shapes,
    # re-run on a growing region while more than one boundary-touching group remains)
    ('SplitCollect',         0x143870, 'code', 'split_collect'),
    ('SplitFlood',           0x1490f0, 'code', 'split_flood'),
    ('SplitGroupBodies',     0x148d30, 'code', 'split_group_bodies'),
    ('ShapeTouchTest',       0x0b9760, 'code', 'shape_touch_test'),
    ('SceneQueryShapes',     0x0dddb0, 'code', 'scene_query_shapes'),
    ('SplitIslands',         0x0c3080, 'code', 'split_islands'),
    ('SplitBodyOp',          0x031b20, 'code', 'split_body_op'),
    ('SplitJobs',            0x140a70, 'code', 'split_jobs'),
    ('SplitNewBodyUpdate',   0x02ece0, 'code', 'split_newbody_update'),
    ('SplitWait',            0x14f570, 'code', 'split_wait'),
    ('SplitBreakageJobs',    0x143930, 'code', 'split_breakage_jobs'),
    ('SplitEntryFinish',     0x14db50, 'code', 'split_entry_finish'),
    ('PhysicsBodyUpdate',    0x0be220, 'code', 'physics_body_update'),
    ('PhysicsBodiesUpdate',  0x0be100, 'code', 'physics_bodies_update'),
    ('SceneShapesChanged',   0x0e7cf0, 'code', 'scene_shapes_changed'),
    ('JobCollisionData',     0x0de750, 'code', 'job_collision_data'),
    ('JobPaintSlices',       0x0de820, 'code', 'job_paint_slices'),
    ('LuaPaint',             0x49aeb0, 'code', 'lua_paint'),
    # other subsystems
    ('ParticlesUpdate',      0x445c70, 'code', 'particles_update'),
    ('FireUpdate',           0x1703a0, 'code', 'fire_update'),
    # functions the plugin calls
    ('MakeHole',             0x148430, 'code', ''),
    ('PaintScene',           0x0e8120, 'code', 'paint_scene'),
    ('BodyWake',             0x031ee0, 'code', ''),
    ('ShapeWorldTransform',  0x4f4cb0, 'code', ''),
    ('ShapeInterpTransform', 0x4f4e30, 'code', ''),
    ('StartLevel',           0x07b5b0, 'code', ''),
    ('RequestState',         0x079d10, 'code', ''),
    ('PlayerSetTransform',   0x0cb0d0, 'code', ''),   # (player, const Transform* feet, bool withPitch); 2.3.0: the
    #                                                  wrapper Lua SetPlayerTransform calls (feet, then the view)
    ('ModById',              0x40a1e0, 'code', ''),
    ('LevelDescCtor',        0x06d330, 'code', ''),
    ('PathResolveLevel',     0x479630, 'code', ''),
    ('TdStringFromCStr',     0x51ded0, 'code', ''),
    ('TdStringCopy',         0x51e090, 'code', ''),
    ('TdStringDtor',         0x51e040, 'code', ''),
    # input record/replay
    ('WndProc',              0x50e5e0, 'code', ''),
    ('MessagePump',          0x5113c0, 'code', ''),
    ('TimerElapsed',         0x528d40, 'code', ''),
    ('WindowIsActive',       0x50fad0, 'code', ''),
    ('GameLog',              0x6b2b10, 'code', 'game_log'),
    ('SeedFromTime',         0x51bd30, 'code', ''),   # srand((int)time(NULL)): Game ctor and a generator at 0x6a61c0
    ('JobRun',               0x518360, 'code', ''),   # job manager: job->Run(), then marks the job done
    ('JobWait',              0x518ed0, 'code', ''),   # wait for a job (non-workers wake the extra worker, then block)
    ('JobEnqueue',           0x518860, 'code', ''),   # (&manager, job): push onto the global queue
    ('JobPop',               0x518750, 'code', ''),   # (&manager) -> job or null
    ('JobSignal',            0x5187b0, 'code', ''),   # (&manager, n): wake n workers
    ('JobRelease',           0x5186b0, 'code', ''),   # drop a reference (deletes the job at zero)
    ('JobIsWorker',          0x518710, 'code', ''),   # current thread is a job-manager worker
    ('JobWorkerCount',       0x5184e0, 'code', ''),   # number of worker threads
    # PhysX offload (Phase 2)
    ('BodyUpdateShapes',     0x02e730, 'code', ''),   # (body, swept, updateTree): shapes' world AABBs, tree placement
    ('NarrowWake',           0x0b6280, 'code', ''),   # (physics, body): wake a body something touches, add to solver
    ('LuaIsBodyActive',      0x4960d0, 'code', ''),   # Lua IsBodyActive(handle) = body+0x140 != 0
    ('LuaMakeHole',          0x499100, 'code', ''),   # Lua MakeHole(pos, r0, r1, r2, silent): (script, args, ret)
    ('LuaArgInt',            0x64b060, 'code', ''),   # (args, index, default) -> int
    ('LuaPushBool',          0x649b10, 'code', ''),   # (ret, bool)
    ('SolverAddBody',        0x6151c0, 'code', ''),   # TSolver::addBody(solver, pose, com, invMass, invInertia, ...)
    ('SolverIslands',        0x611630, 'code', ''),   # (solver): islands from the step's constraints, their first reader
    ('PlayerConstraints',    0x0c5b80, 'code', ''),   # (player, solver): grab (held +0x7b0, anchor +0x7e0) and more
    ('MutexLock',            0x5279e0, 'code', ''),   # std::mutex lock (NarrowWake: Physics+0xa2f80)
    ('MutexUnlock',          0x527b60, 'code', ''),   # std::mutex unlock (jmp thunk)
    ('ScenePointInWater',    0x0e4c90, 'code', ''),   # (scene, point, float* depth, Water** out) -> in water (Lua IsPointInWater)
    ('ShapeUpdateBounds',    0x4f4460, 'code', ''),   # (shape, swept, updateTree): world AABB from the body pose
    ('TreeUpdateShape',      0x0ba580, 'code', ''),   # (physics, shape): place/refit the shape's AABB-tree node
    ('SoundListMerge',       0x0bda10, 'code', ''),   # (?, jobs): per-job impact sound events -> Physics+0xa3058
    ('VoxPalette',           0x111650, 'code', ''),   # (Voxels*) -> palette entries (40 bytes, material type at +4)
    ('EngineAlloc',          0x51bfb0, 'code', ''),   # (size) -> memory (the engine's allocator)
    ('EngineFree',           0x51c040, 'code', ''),   # (ptr)
    # entity lifetime (scalar deleting destructors, vftable slot 0)
    ('BodyDtor',             0x0bff40, 'code', ''),   # Body (vftable 0x1409a44c0)
    ('ShapeDtor',            0x4f4350, 'code', ''),   # Shape (vftable 0x140a46868); frees the Voxels at +0xf0
    # data
    ('FrameDtReadReturn',    0x0738da, 'data', ''),   # return address of the frame-dt timer read in FrameUpdate
    ('GamePtr',              0x1cb2ff0, 'data', ''),
    ('JobManagerPtr',        0x1e9ced8, 'data', ''),  # TJobManager* (queue ring +0x40, workers' semaphore +0x100)
    ('NoImpulseDesc',        0xc30070, 'data', ''),
    ('MaterialStrength',     0xc30708, 'data', ''),   # float per material type: contact break strength (x 1200)
    ('ShapeCtor',            0x4f4140, 'code', ''),   # Shape::Shape(this, parent): flags start at 0x30 (no static/dynamic bits)
    ('ShapeVftable',         0xa80668, 'data', ''),   # Shape's vftable: a live shape starts with it (dead: Entity's)
    # broadphase AABB trees (physics+8.. +0x30: two static, two per dynamic state; leaves hold the shapes' exact boxes)
    ('TreeInsert',           0x5399d0, 'code', ''),   # (treeRef, &min, &max, shape) -> node
    ('TreeUpdateLeaf',       0x53a850, 'code', ''),   # (treeRef, node, &min, &max)
    ('TreeRemove',           0x539aa0, 'code', ''),   # (treeRef, node)
    ('TreeClear',            0x539910, 'code', ''),   # (treeRef): frees every node, a new empty tree object
    ('ListReserve',          0x0e1f80, 'code', ''),   # (list {count, cap, data, inline}, capacity): engine-allocated
]


def main():
    ap = argparse.ArgumentParser()
    tag_ = GAME_VERSION.replace('.', '_')
    ap.add_argument('--binary', default=os.path.join(REPO, 'research', 're', 'bin', f'teardown_{tag_}_unpacked.exe'))
    a = ap.parse_args()
    pe = pefile.PE(a.binary, fast_load=True)
    img = pe.get_memory_mapped_image()
    stamp = pe.FILE_HEADER.TimeDateStamp
    size = pe.OPTIONAL_HEADER.SizeOfImage
    tag = hashlib.sha256(open(a.binary, 'rb').read()).hexdigest()[:8]

    lines = [
        '// Generated by tools/gen_addresses.py from the decrypted teardown.exe. Do not edit.',
        f'// PE timestamp {stamp:#x}, SizeOfImage {size:#x}, decrypted-copy sha256 prefix {tag}.',
        f'TD_BUILD({stamp:#x}, {size:#x}, "{GAME_VERSION}")',
    ]
    for name, rva, kind, label in ENTRIES:
        if kind == 'code':
            b = img[rva:rva + 16]
            hexbytes = ', '.join(f'0x{x:02x}' for x in b)
            lines.append(f'TD_CODE({name}, {rva:#x}, "{label}", {{{hexbytes}}})')
        else:
            lines.append(f'TD_DATA({name}, {rva:#x})')
    out = os.path.join(REPO, 'src', 'td', f'addresses_{tag_}.inc')
    os.makedirs(os.path.dirname(out), exist_ok=True)
    open(out, 'w', newline='\n').write('\n'.join(lines) + '\n')
    print('wrote', out, len(ENTRIES), 'entries')


if __name__ == '__main__':
    main()
