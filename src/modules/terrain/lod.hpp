#pragma once

#include "../Module.hpp"

// Level of detail for far chunks.
//
// With a big render distance the game draws every face of every far chunk, which is slow. This module
// keeps the chunks near the player exactly as the game builds them and, the farther a chunk is, leaves
// out more of its faces: small decorations and undersides first, then low steps and the sides of
// leaves, and at the far end everything except the tops.
//
// The chunks are still the real ones; only some of their faces are not drawn. Visual only.
class LodModule : public Module {
public:
    LodModule();
    ~LodModule() override;

    void onInit() override;
    void onEnable() override;
    void onDisable() override;
    void loadConfig(const nlohmann::json& j) override;
    void saveConfig(nlohmann::json& j) override;

private:
    void applySettings();
    void installHooks();

    bool m_hooked = false;

    // Config. Distances are in chunks (16 blocks). 0 switches that step off.
    bool m_lodDecor = true;        // skip small decorations and undersides in far chunks
    bool m_lodSides = true;        // skip low steps and leaf sides in farther chunks
    float m_lod1Chunks = 8.0f;     // from here: decorations and undersides are left out
    float m_lod2Chunks = 16.0f;    // from here: one-block steps and the sides of leaves are left out
    float m_lod3Chunks = 32.0f;    // from here: only the tops are drawn

    // Experiment: does the game draw anything beyond its own render distance?
    bool m_lodTest = false;        // add a bright magenta wall outside the edge chunks
    float m_lodTestRing = 5.0f;    // chunks from the player where the wall is attached (the edge chunks)
    float m_lodTestBlocks = 96.0f; // how far outside that ring the wall stands (x4 blocks: 96 = 384 blocks)
};
