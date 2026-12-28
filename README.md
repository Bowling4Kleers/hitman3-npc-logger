# NPC Logger (NpcTagger) for HITMAN 3

**Private repository: share only with invited people, do not make public.**

A ZHMModSDK plugin for HITMAN 3 (World of Assassination), single player / offline. The plugin and DLL are named
**NpcTagger**. It tags NPCs in game, per level, keeps a saved list, and shows labels and boxes over tagged NPCs.

## Features
- **F9** tags or untags the NPC in the centre of the screen (physics ray first, then a 6 degree aim cone).
- **F10** turns labels on or off.
- SDK overlay window "NPC TAGGER": tags on this level, all active NPCs (nearest first), session history, groups
  (colours, show/hide, "new tags go into"), settings (labels, boxes, distance, hotkeys, click-to-tag, aim cone).
- Tags are saved to `<game>\Retail\NpcTagger\tags.json` per level and matched by entity id. The file can be edited by
  hand while the game runs; the plugin reloads it within about 2 s.
- **Highlight by outfit:** every NPC wearing a given outfit kit (optionally one charset / variation) gets a label and a
  box, tagged or not.
- Commands through `commands.txt` -> `results.jsonl`: `ping`, `info`, `tags`, `list`, `tag`, `untag`,
  `highlight <kit> [charset] [variation]`, `highlight off`, `tagmatches [group]`.

Full details are in [NpcTagger/README.txt](NpcTagger/README.txt).

## Outfit Studio crossover
Outfit Studio's "In game (NPC Tagger)" panel drives the outfit highlight: it writes
`<game>\Retail\NpcTagger\highlight.json`, reads `highlight_status.json` back (level, match count, matching NPCs) and
appends `highlight` / `tagmatches` lines to `commands.txt`. Keep the plugin name `NpcTagger` and that folder as they
are, or Outfit Studio can't find the plugin.

## Build
Built against [ZHMModSDK](https://github.com/OrfeasZ/ZHMModSDK) **v4.2.1** (commit `70fae621`).
1. Copy the `NpcTagger\` folder into the SDK's `Mods\` folder.
2. Add `NpcTagger` to the `MODS` list in the SDK's top-level `CMakeLists.txt`.
3. From a Visual Studio 2022 x64 developer prompt, configure the SDK as its README says (`cmake --preset x64-Release`),
   then run `cmake --build _build\x64-Release --target NpcTagger`.
4. Copy `_build\x64-Release\Mods\NpcTagger\NpcTagger.dll` to `<game>\Retail\mods\` and enable it in the SDK mod menu
   (or add `[npctagger]` to `<game>\Retail\mods.ini`).

Settings in `mods.ini` under `[npctagger]`: `show_labels`, `show_boxes`, `show_distance`, `show_aim_hint`, `hotkeys`,
`max_label_distance`, `aim_cone_deg`, `tag_key` / `label_key` (virtual-key codes; default 120 = F9, 121 = F10).
