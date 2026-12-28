NpcTagger - ZHMModSDK plugin: tag NPCs in-game, per level, with a saved list and in-game labels.

In game
  F9            tag / untag the NPC in the centre of the screen (physics ray first, then a 6 degree aim cone)
  F10           labels on / off
  SDK overlay   menu button "NPC TAGGER" opens the window:
                  Tagged here  - this level's tags: group filter, distance, Edit (label, note, groups), Colour, Untag
                  All NPCs     - every active NPC, nearest first, filter box, Tag / Untag buttons
                  Session      - what you tagged / untagged this game session + every saved level
                  Groups       - add groups, colour, show/hide their labels, "Use for new", delete
                  Settings     - labels, boxes, distance, aim hint, hotkeys, click-to-tag, max distance, aim cone, reload
  Click to tag  (Settings) with the overlay open, left-click an NPC in the world to tag / untag it
Tagged NPCs get a coloured label over their head (name or your label, groups, distance) and a box around them.
The NPC in the crosshair shows a small "F9: tag" hint.

Groups: a tagged NPC can be in any number of groups (Edit -> Groups, comma separated or tick boxes).
  "New tags go into" at the top of the window puts every new F9 / click tag into that group.
  The label shows the groups and uses the first group's colour; hiding a group hides its labels.

Highlight by outfit (r4): every NPC wearing one outfit kit (optionally one charset / variation) gets a label and a box,
  tagged or not. Set it from Outfit Studio ("In game" panel) or by writing highlight.json:
    {"on": true, "kit": "Paris_Guard_Security_M_HPA903", "charset": 0, "variation": 2, "label": "", "color": 4}
  (charset / variation -1 or left out = any; read within about a second). highlight_status.json answers with the level,
  the match count and the matching NPCs. The window shows "Highlighting ...: N NPC(s) here" with "Tag them all"
  (into the group typed next to it) and "Clear highlight". Commands: highlight <kit> [charset] [variation] | highlight off
  | tagmatches [group]. The "All NPCs" list / list command also report each NPC's charset and variation.

Editing tags.json by hand (game open or closed): the plugin re-reads the file within ~2 s of a change
  (or Settings -> "Reload tags.json now"). Keep "key". Per NPC use "groups": ["guards", "vip"]
  (or "group": "guards"), "label", "note", "color" (0-5). Top level "groups": [{"name":"guards","color":2,"show":true}]
  (or just ["guards", "vip"]). Unknown group names are created automatically. A file with a JSON error is
  ignored and the old tags are kept (trace.txt says why; a copy is saved as tags.unreadable-<time>.json).

Files: <game>\Retail\NpcTagger\
  tags.json                    all tags grouped by level (scene path), saved on every change, loaded at game start.
                               An NPC is matched by its entity id (stable per scene), repo id and name are kept too.
  sessions\session-<stamp>.json  this session's tag / untag events and the NPCs tagged in it
  trace.txt                    log
  commands.txt -> results.jsonl  ping | info | tags | list [radius] | tag <name|#entityid|nearest|aimed> | untag <...|all>
                               | highlight <kit> [c] [v] | highlight off | tagmatches [group]
  highlight.json -> highlight_status.json   outfit highlight (see above)
  autotest.txt                 runner autotest (datadir NpcTagger): tags the nearest NPCs and checks tags.json (used by the automation runner in the main repo)

mods.ini [npctagger]: show_labels, show_boxes, show_distance, show_aim_hint, hotkeys, max_label_distance,
aim_cone_deg, tag_key / label_key (Windows virtual-key codes, default 120 = F9, 121 = F10).

Build: copy this NpcTagger folder into ZHMModSDK v4.2.1 Mods\, add NpcTagger to the MODS list in the SDK's CMakeLists.txt,
  run cmake --build _build\x64-Release --target NpcTagger, and copy NpcTagger.dll to <game>\Retail\mods.
