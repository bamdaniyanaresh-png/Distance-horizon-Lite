# LodLite

A LeviLauncher mod for Minecraft Bedrock (1.26.7x) that makes a big render distance cheaper.

The chunks near you stay exactly as the game builds them. The farther a chunk is, the more of its
faces are left out. The chunks are still the real ones, nothing is faked. Visual only.

| Step | Default | What is left out |
|---|---|---|
| near | below 8 chunks | nothing |
| level 1 | from 8 chunks | undersides, and small decorations drawn as normal blocks (torches, fences, flowers that use block faces ...) |
| level 2 | from 16 chunks | one-block steps (the low side walls), and the sides of leaves |
| level 3 | from 32 chunks | all side faces, only the tops are drawn |

Set a distance to 0 to switch that step off. Distances are in chunks (16 blocks). Use the game's own
render distance setting to see the far chunks.

## Limits

- It only removes faces. It does not load chunks the game has not loaded, and it does not change how
  much the game loads or generates.
- Plants that are drawn as crossed planes (grass, flowers) do not go through the face functions, so
  they are not left out yet.
- Far chunks are built through the game's old block path, so building them can be a bit slower; the
  scene itself has fewer faces.
- Not tested in game yet. If something looks wrong, `/sdcard/games/LodLite/debug.txt` has a short log.

## Build

Same as the other projects: push to GitHub, the workflow builds `LodLite.levipack`, import it in
LeviLauncher.
