#include "lod.hpp"

#include "core/TerrainBuild.hpp"
#include "core/memory/Hooks.hpp"
#include <bedrocktools/events/EventBus.hpp>
#include <bedrocktools/memory/Signatures.hpp>
#include <bedrocktools/sdk/Memory.hpp>
#include <bedrocktools/sdk/Offsets.hpp>
#include <bedrocktools/sdk/client/ClientInstance.hpp>
#include <bedrocktools/sdk/render/Block.hpp>
#include <bedrocktools/sdk/render/ChunkMesh.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

using bedrocktools::sdk::field;
using Vec3Raw = bedrocktools::sdk::Vec3;
using BlockPosRaw = bedrocktools::sdk::BlockPos;

using FaceFn = void (*)(void*, void*, const void*, const Vec3Raw*, const void*);
using BlockSourceIsSolidBlockingBlockFn = bool (*)(void*, const BlockPosRaw*);
using PipelineFn = bool (*)(const void*, bool);
using BlockGraphicsFn = const void* (*)(const void*);
using SetDirtyFn = void (*)(bedrocktools::sdk::RenderChunkCoordinator*, const BlockPosRaw*, const BlockPosRaw*, bool, bool, bool);

std::atomic_bool g_enabled{false};
std::atomic_bool g_decor{true};
std::atomic_bool g_sides{true};
std::atomic<float> g_dist[3] = {{8.0f}, {16.0f}, {32.0f}};  // chunks; 0 = step off
std::atomic<int> g_playerChunkX{0};
std::atomic<int> g_playerChunkZ{0};
std::atomic_bool g_havePlayer{false};
std::atomic_bool g_rebuildPending{false};
std::atomic_bool g_test{false};
std::atomic<float> g_testRing{5.0f};
std::atomic<float> g_testBlocks{96.0f};

SetDirtyFn g_setDirty = nullptr;
BlockSourceIsSolidBlockingBlockFn g_isSolidBlocking = nullptr;
BlockGraphicsFn g_blockGraphics = nullptr;
PipelineFn g_pipelineOriginal = nullptr;
bedrocktools::hooks::Handle g_pipelineHook = nullptr;

struct FaceHook {
    bedrocktools::hooks::Handle handle = nullptr;
    FaceFn original = nullptr;
};
FaceHook g_faceHooks[6] = {};

// Diagnostics go to /sdcard/games/LodLite/debug.txt so they can be read without any log viewer.
void dbg(const std::string& line) {
    static std::mutex mutex;
    static int written = 0;
    static std::string appFile;  // fallback inside the game's own folder, which it can always write to
    std::scoped_lock lock(mutex);
    if (written++ > 300) return;
    if (written == 1) {
        std::error_code ec;
        std::filesystem::create_directories("/sdcard/games/LodLite", ec);
        if (FILE* cmd = std::fopen("/proc/self/cmdline", "r")) {
            char name[256] = {};
            std::fread(name, 1, sizeof(name) - 1, cmd);
            std::fclose(cmd);
            if (name[0]) appFile = std::string("/sdcard/Android/data/") + name + "/files/LodLite_debug.txt";
        }
    }
    const char* mode = written == 1 ? "w" : "a";
    if (FILE* f = std::fopen("/sdcard/games/LodLite/debug.txt", mode)) {
        std::fputs(line.c_str(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
    if (!appFile.empty()) {
        if (FILE* f = std::fopen(appFile.c_str(), mode)) {
            std::fputs(line.c_str(), f);
            std::fputc('\n', f);
            std::fclose(f);
        }
    }
}

// ---------------------------------------------------------------------------------------------
// How far is a chunk? 0 = near (untouched), 1..3 = farther and farther.

int levelFor(int chunkX, int chunkZ, int playerX, int playerZ) {
    const float dx = static_cast<float>(chunkX - playerX);
    const float dz = static_cast<float>(chunkZ - playerZ);
    const float d = std::sqrt(dx * dx + dz * dz);
    int level = 0;
    for (int i = 0; i < 3; ++i) {
        const float step = g_dist[i].load(std::memory_order_relaxed);
        if (step > 0.0f && d >= step) level = i + 1;
    }
    return level;
}

// The level of the chunk piece the game is building right now.
int currentLevel(const bedrocktools::core::terrain::Build& build) {
    if (!g_havePlayer.load(std::memory_order_acquire) || !build.geometry) return 0;
    const BlockPosRaw chunk = build.geometry->position();
    return levelFor(chunk.x >> 4, chunk.z >> 4, g_playerChunkX.load(std::memory_order_relaxed),
                    g_playerChunkZ.load(std::memory_order_relaxed));
}

// ---------------------------------------------------------------------------------------------
// What kind of block is this?

enum BlockKind : std::uint8_t { kNormal = 0, kDecor, kLeaves };

BlockKind kindOfName(std::string_view name) {
    constexpr std::string_view prefix = "minecraft:";
    if (!name.starts_with(prefix)) return kNormal;
    name.remove_prefix(prefix.size());

    static const std::unordered_set<std::string_view> decor = {
        "tallgrass", "short_grass", "tall_grass", "double_plant", "fern", "large_fern", "deadbush", "dead_bush",
        "dandelion", "poppy", "blue_orchid", "allium", "azure_bluet", "oxeye_daisy", "cornflower",
        "lily_of_the_valley", "wither_rose", "red_flower", "yellow_flower", "sunflower", "lilac", "rose_bush",
        "peony", "pitcher_plant", "torchflower", "pink_petals", "wildflowers", "leaf_litter", "vine",
        "glow_lichen", "web", "torch", "soul_torch", "redstone_torch", "redstone_wire", "rail", "lever",
        "tripwire", "tripwire_hook", "ladder", "flower_pot", "sea_pickle", "kelp", "seagrass", "bamboo",
        "sweet_berry_bush", "wheat", "carrots", "potatoes", "beetroot", "brown_mushroom", "red_mushroom",
        "cave_vines", "hanging_roots", "small_dripleaf_block", "sugar_cane", "reeds", "lantern", "chain",
        "iron_bars", "end_rod", "snow_layer",
    };
    if (decor.find(name) != decor.end()) return kDecor;
    if (name.ends_with("_sapling") || name.ends_with("_tulip") || name.ends_with("_button")
        || name.ends_with("_pressure_plate") || name.ends_with("_sign") || name.ends_with("_hanging_sign")
        || name.ends_with("_banner") || name.ends_with("_candle") || name.ends_with("_rail")
        || name.ends_with("_fence") || name.ends_with("_fence_gate") || name.ends_with("_carpet")
        || name.ends_with("_coral") || name.ends_with("_coral_fan") || name.ends_with("_head"))
        return kDecor;
    if (name == "leaves" || name == "leaves2" || name.ends_with("_leaves")) return kLeaves;
    return kNormal;
}

BlockKind kindOf(const void* block) {
    thread_local std::unordered_map<const void*, BlockKind> cache;
    const auto found = cache.find(block);
    if (found != cache.end()) return found->second;
    const auto name = static_cast<const bedrocktools::sdk::Block*>(block)->fullNameView();
    const BlockKind kind = (name.empty() || name.size() > 256) ? kNormal : kindOfName(name);
    cache.emplace(block, kind);
    return kind;
}

// ---------------------------------------------------------------------------------------------
// The face hooks: in a far chunk, some faces are simply not drawn.

constexpr int kFaceDown = 0;
constexpr int kFaceUp = 1;

// TEST MODE. Tells us whether the game draws something that lies beyond its own render distance.
// In chunks that are about at the edge of what the game loads, one bright magenta wall is added far
// outside, built from the game's own face function and then moved into place.
void emitTestWall(FaceFn original, void* tessellator, void* meshTessellator, const void* block,
                  const Vec3Raw* position, const void* texture, const bedrocktools::core::terrain::Build& build) {
    if (!g_test.load(std::memory_order_relaxed) || !g_havePlayer.load(std::memory_order_acquire)) return;
    const BlockPosRaw chunk = build.geometry->position();
    const float dx = static_cast<float>((chunk.x >> 4) - g_playerChunkX.load(std::memory_order_relaxed));
    const float dz = static_cast<float>((chunk.z >> 4) - g_playerChunkZ.load(std::memory_order_relaxed));
    const float dist = std::sqrt(dx * dx + dz * dz);
    const float ring = g_testRing.load(std::memory_order_relaxed);
    if (dist < ring || dist >= ring + 1.0f) return;

    thread_local std::uint64_t lastSerial = 0;
    if (lastSerial == build.serial) return;  // one wall per chunk piece
    lastSerial = build.serial;

    const float length = std::sqrt(dx * dx + dz * dz);
    const float dirX = length > 0.01f ? dx / length : 1.0f;
    const float dirZ = length > 0.01f ? dz / length : 0.0f;
    const float away = g_testBlocks.load(std::memory_order_relaxed) * 4.0f;  // slider 0..100 = 0..400 blocks
    const float baseX = std::floor(position->x) + 0.5f + dirX * away;
    const float baseZ = std::floor(position->z) + 0.5f + dirZ * away;
    const float baseY = std::floor(position->y);
    const float perpX = -dirZ, perpZ = dirX;
    constexpr float halfWidth = 24.0f;

    auto& mesh = static_cast<bedrocktools::sdk::Tessellator*>(meshTessellator)->meshData();
    for (int side = 0; side < 2; ++side) {  // two quads, one facing each way, so culling cannot hide it
        const std::size_t first = mesh.positions().size();
        original(tessellator, meshTessellator, block, position, texture);
        auto positions = mesh.mutablePositions();
        auto colors = mesh.colors();
        if (positions.size() != first + 4) return;
        const float cx = static_cast<float>(chunk.x), cy = static_cast<float>(chunk.y), cz = static_cast<float>(chunk.z);
        const float xs[4] = {-halfWidth, halfWidth, halfWidth, -halfWidth};
        const float ys[4] = {-8.0f, -8.0f, 56.0f, 56.0f};
        for (int k = 0; k < 4; ++k) {
            const int j = side == 0 ? k : 3 - k;
            positions[first + k] = {baseX + perpX * xs[j] - cx, baseY + ys[j] - cy, baseZ + perpZ * xs[j] - cz};
            if (first + k < colors.size()) colors[first + k] = 0xFFFF00FFu;
        }
    }
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1) < 5)
        dbg("test wall at chunk " + std::to_string(chunk.x >> 4) + "," + std::to_string(chunk.z >> 4) + " dist="
            + std::to_string(dist) + " base=" + std::to_string(baseX) + "," + std::to_string(baseY) + ","
            + std::to_string(baseZ));
}

void renderFace(int face, FaceFn original, void* tessellator, void* meshTessellator, const void* block,
                const Vec3Raw* position, const void* texture) {
    if (!original) return;
    const auto* build = bedrocktools::core::terrain::current();
    if (!g_enabled.load(std::memory_order_relaxed) || !tessellator || !meshTessellator || !block || !position
        || !build || !build->geometry) {
        original(tessellator, meshTessellator, block, position, texture);
        return;
    }

    if (face == kFaceUp) emitTestWall(original, tessellator, meshTessellator, block, position, texture, *build);

    const int level = currentLevel(*build);
    if (level == 0) {
        original(tessellator, meshTessellator, block, position, texture);
        return;
    }

    static std::atomic<std::uint64_t> skipped[4] = {};
    const BlockKind kind = kindOf(block);
    bool skip = false;

    if (level >= 1 && g_decor.load(std::memory_order_relaxed)) {
        if (kind == kDecor || face == kFaceDown) skip = true;
    }
    if (!skip && face >= 2 && g_sides.load(std::memory_order_relaxed)) {
        if (level >= 3) {
            skip = true;  // very far: only tops
        } else if (level >= 2) {
            if (kind == kLeaves) {
                skip = true;
            } else if (g_isSolidBlocking) {
                // A side face that is only a one-block step: the block below its open side is solid.
                static constexpr int dx[6] = {0, 0, 0, 0, -1, 1};
                static constexpr int dz[6] = {0, 0, -1, 1, 0, 0};
                void* region = field<void*>(tessellator, bedrocktools::sdk::offsets::BlockTessellator::mRegion);
                if (region) {
                    const BlockPosRaw below = {static_cast<int>(std::floor(position->x)) + dx[face],
                                               static_cast<int>(std::floor(position->y)) - 1,
                                               static_cast<int>(std::floor(position->z)) + dz[face]};
                    if (g_isSolidBlocking(region, &below)) skip = true;
                }
            }
        }
    }

    if (skip) {
        const auto count = skipped[level].fetch_add(1, std::memory_order_relaxed) + 1;
        if (count == 1 || count % 500000 == 0)
            dbg("level " + std::to_string(level) + ": " + std::to_string(count) + " faces left out");
        return;
    }
    original(tessellator, meshTessellator, block, position, texture);
}

template <int Face>
void faceTrampoline(void* a0, void* a1, const void* a2, const Vec3Raw* a3, const void* a4) {
    renderFace(Face, g_faceHooks[Face].original, a0, a1, a2, a3, a4);
}

constexpr std::array<bedrocktools::memory::SignatureId, 6> kFaceSignatures = {
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceDown,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceUp,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceNorth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceSouth,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceWest,
    bedrocktools::memory::SignatureId::BlockTessellatorTessellateFaceEast,
};

constexpr std::array<FaceFn, 6> kFaceTrampolines = {
    &faceTrampoline<0>, &faceTrampoline<1>, &faceTrampoline<2>,
    &faceTrampoline<3>, &faceTrampoline<4>, &faceTrampoline<5>,
};

// The game has a faster "new tessellation" path for plain cubes that never calls the per-face
// functions above. In far chunks we ask for the old path, so those cubes go through our hooks too.
// Near chunks keep the fast path.
bool pipelineDetour(const void* block, bool onlyNew) {
    const bool native = g_pipelineOriginal(block, onlyNew);
    if (!native || !block || !g_enabled.load(std::memory_order_relaxed)) return native;
    const auto* build = bedrocktools::core::terrain::current();
    if (!build || currentLevel(*build) == 0) return native;
    const void* graphics = g_blockGraphics ? g_blockGraphics(block) : nullptr;
    if (!graphics) return native;
    const auto shape = field<std::uint32_t>(graphics, bedrocktools::sdk::offsets::BlockGraphics::mBlockShape);
    return shape != 0;  // shape 0 is a plain cube: use the old path
}

template <typename Fn>
bedrocktools::hooks::Handle installHook(bedrocktools::memory::SignatureId id, void* detour, Fn* original) {
    const std::uintptr_t address = bedrocktools::memory::resolve(id);
    if (!address) return nullptr;
    return bedrocktools::hooks::install(reinterpret_cast<void*>(address), detour, reinterpret_cast<void**>(original));
}

// ---------------------------------------------------------------------------------------------
// Every frame: remember which chunk the player is in, and when it changes ask the renderer to rebuild
// only the chunks that moved from one level to another.

struct ChunkRef { int x, z; };

void rebuildPendingMeshes(bedrocktools::sdk::ClientInstance* client) {
    if (!g_rebuildPending.exchange(false, std::memory_order_acq_rel)) return;
    if (!bedrocktools::core::terrain::invalidateAll(client)) g_rebuildPending.store(true, std::memory_order_release);
}

void updateRings(bedrocktools::sdk::ClientInstance* client) {
    if (!g_enabled.load(std::memory_order_relaxed) || !client) return;
    auto* player = client->localPlayer();
    if (!player) return;

    static std::vector<ChunkRef> pending;
    const auto pos = player->position();
    const int cx = static_cast<int>(std::floor(pos.x / 16.0f));
    const int cz = static_cast<int>(std::floor(pos.z / 16.0f));
    const int oldX = g_playerChunkX.load(std::memory_order_relaxed);
    const int oldZ = g_playerChunkZ.load(std::memory_order_relaxed);

    if (!g_havePlayer.load(std::memory_order_acquire)) {
        g_playerChunkX.store(cx, std::memory_order_relaxed);
        g_playerChunkZ.store(cz, std::memory_order_relaxed);
        g_havePlayer.store(true, std::memory_order_release);
        g_rebuildPending.store(true, std::memory_order_release);
        dbg("player chunk " + std::to_string(cx) + "," + std::to_string(cz));
        return;
    }

    if (cx != oldX || cz != oldZ) {
        if (std::abs(cx - oldX) > 4 || std::abs(cz - oldZ) > 4) {
            // A jump (teleport, new world): rebuild everything once.
            pending.clear();
            g_playerChunkX.store(cx, std::memory_order_relaxed);
            g_playerChunkZ.store(cz, std::memory_order_relaxed);
            g_rebuildPending.store(true, std::memory_order_release);
        } else {
            float reach = 0.0f;
            for (const auto& d : g_dist) reach = std::max(reach, d.load(std::memory_order_relaxed));
            const int r = std::min(110, static_cast<int>(std::ceil(reach)) + 2);
            for (int qx = cx - r; qx <= cx + r; ++qx) {
                for (int qz = cz - r; qz <= cz + r; ++qz) {
                    if (levelFor(qx, qz, oldX, oldZ) != levelFor(qx, qz, cx, cz)) pending.push_back({qx, qz});
                }
            }
            g_playerChunkX.store(cx, std::memory_order_relaxed);
            g_playerChunkZ.store(cz, std::memory_order_relaxed);
        }
    }

    if (pending.empty() || !g_setDirty) return;
    auto* renderer = client->levelRenderer();
    if (!renderer) return;
    int budget = 16;  // chunk columns rebuilt per frame; the rest waits for the next frames
    while (budget-- > 0 && !pending.empty()) {
        const ChunkRef c = pending.back();
        pending.pop_back();
        const BlockPosRaw lo = {c.x * 16, -64, c.z * 16};
        const BlockPosRaw hi = {c.x * 16 + 15, 320, c.z * 16 + 15};
        renderer->forEachChunkCoordinator([&](auto& coordinator) { g_setDirty(&coordinator, &lo, &hi, true, false, false); });
    }
}

}  // namespace

LodModule::LodModule()
    : Module("LOD", "Far chunks are drawn with fewer faces, so a big render distance costs less. Visual only.") {}

LodModule::~LodModule() {
    g_enabled.store(false, std::memory_order_relaxed);
}

void LodModule::applySettings() {
    g_decor.store(m_lodDecor, std::memory_order_relaxed);
    g_sides.store(m_lodSides, std::memory_order_relaxed);
    m_lod1Chunks = std::clamp(m_lod1Chunks, 0.0f, 100.0f);
    m_lod2Chunks = std::clamp(m_lod2Chunks, 0.0f, 100.0f);
    m_lod3Chunks = std::clamp(m_lod3Chunks, 0.0f, 100.0f);
    g_dist[0].store(m_lod1Chunks, std::memory_order_relaxed);
    g_dist[1].store(m_lod2Chunks, std::memory_order_relaxed);
    g_dist[2].store(m_lod3Chunks, std::memory_order_relaxed);
    g_test.store(m_lodTest, std::memory_order_relaxed);
    g_testRing.store(std::clamp(m_lodTestRing, 0.0f, 100.0f), std::memory_order_relaxed);
    g_testBlocks.store(std::clamp(m_lodTestBlocks, 0.0f, 100.0f), std::memory_order_relaxed);
}

void LodModule::installHooks() {
    if (m_hooked) return;

    g_isSolidBlocking = reinterpret_cast<BlockSourceIsSolidBlockingBlockFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockSourceIsSolidBlockingBlock));
    g_blockGraphics = reinterpret_cast<BlockGraphicsFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::BlockGraphicsForBlock));
    g_setDirty = reinterpret_cast<SetDirtyFn>(
        bedrocktools::memory::resolve(bedrocktools::memory::SignatureId::RenderChunkCoordinatorSetDirty));
    if (!g_blockGraphics || !bedrocktools::core::terrain::install()) return;

    if (!g_pipelineHook) {
        g_pipelineHook = installHook(bedrocktools::memory::SignatureId::BlockTessellatorPipelineUseNewTessellation,
                                     reinterpret_cast<void*>(pipelineDetour), &g_pipelineOriginal);
    }
    for (std::size_t i = 0; i < 6; ++i) {
        if (!g_faceHooks[i].handle) {
            g_faceHooks[i].handle = installHook(kFaceSignatures[i], reinterpret_cast<void*>(kFaceTrampolines[i]),
                                                &g_faceHooks[i].original);
        }
    }

    m_hooked = g_pipelineHook != nullptr;
    for (const auto& hook : g_faceHooks) m_hooked = m_hooked && hook.handle;
    dbg("hooks: pipeline=" + std::to_string(g_pipelineHook != nullptr) + " faces="
        + std::to_string(g_faceHooks[0].handle != nullptr) + std::to_string(g_faceHooks[1].handle != nullptr)
        + std::to_string(g_faceHooks[2].handle != nullptr) + std::to_string(g_faceHooks[3].handle != nullptr)
        + std::to_string(g_faceHooks[4].handle != nullptr) + std::to_string(g_faceHooks[5].handle != nullptr)
        + " solid=" + std::to_string(g_isSolidBlocking != nullptr) + " dirty=" + std::to_string(g_setDirty != nullptr)
        + " hooked=" + std::to_string(m_hooked));
}

void LodModule::onInit() {
    dbg("onInit");
    setMasterEnabled(true);
    applySettings();
    bedrocktools::events::bus().subscribe<bedrocktools::events::ClientInstanceUpdateEvent>(
        [](auto& event) {
            rebuildPendingMeshes(event.clientInstance);
            updateRings(event.clientInstance);
        });
}

void LodModule::onEnable() {
    dbg("onEnable called");
    applySettings();
    if (!m_hooked) installHooks();
    g_enabled.store(m_hooked, std::memory_order_release);
    if (m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void LodModule::onDisable() {
    g_enabled.store(false, std::memory_order_release);
    if (m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void LodModule::loadConfig(const nlohmann::json& j) {
    Module::loadConfig(j);
    if (j.contains("m_lodDecor")) m_lodDecor = j["m_lodDecor"].get<bool>();
    if (j.contains("m_lodSides")) m_lodSides = j["m_lodSides"].get<bool>();
    if (j.contains("m_lod1Chunks")) m_lod1Chunks = j["m_lod1Chunks"].get<float>();
    if (j.contains("m_lod2Chunks")) m_lod2Chunks = j["m_lod2Chunks"].get<float>();
    if (j.contains("m_lod3Chunks")) m_lod3Chunks = j["m_lod3Chunks"].get<float>();
    if (j.contains("m_lodTest")) m_lodTest = j["m_lodTest"].get<bool>();
    if (j.contains("m_lodTestRing")) m_lodTestRing = j["m_lodTestRing"].get<float>();
    if (j.contains("m_lodTestBlocks")) m_lodTestBlocks = j["m_lodTestBlocks"].get<float>();
    applySettings();
    // Changed settings only show up once the chunks are built again.
    if (enabled && m_hooked) g_rebuildPending.store(true, std::memory_order_release);
}

void LodModule::saveConfig(nlohmann::json& j) {
    Module::saveConfig(j);
    j["m_lodDecor"] = m_lodDecor;
    j["m_lodSides"] = m_lodSides;
    j["m_lod1Chunks"] = m_lod1Chunks;
    j["m_lod2Chunks"] = m_lod2Chunks;
    j["m_lod3Chunks"] = m_lod3Chunks;
    j["m_lodTest"] = m_lodTest;
    j["m_lodTestRing"] = m_lodTestRing;
    j["m_lodTestBlocks"] = m_lodTestBlocks;
}
