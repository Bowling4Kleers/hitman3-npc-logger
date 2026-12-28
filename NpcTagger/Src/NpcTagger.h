#pragma once

#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "IPluginInterface.h"

#include <Glacier/SGameUpdateEvent.h>
#include <Glacier/ZLevelManager.h>
#include <Glacier/ZMath.h>
#include <Glacier/ZScene.h>

class ZActor;

// NpcTagger: tag NPCs in-game, per level, with a saved list and in-game labels.
//
//   F9   tag / untag the NPC you are looking at (centre of the screen)
//   F10  show / hide the labels
//   SDK menu "NPC TAGGER": tag window (tagged list, all NPCs with Tag buttons, session log, settings).
//   With "Click to tag" on (SDK overlay open), a left click on an NPC in the world tags / untags it.
//
// Files (<game>\Retail\NpcTagger\):
//   tags.json                 every tag, grouped by level (scene); loaded at start, saved on every change
//   sessions\<stamp>.json     what was tagged / untagged in this game session
//   trace.txt, results.jsonl  log, answers to commands.txt (runner plugin_cmd)
//   autotest.txt -> autotest_state.txt / autotest_done.json   (runner autotest, datadir NpcTagger)
class NpcTagger : public IPluginInterface {
public:
    NpcTagger() = default;
    ~NpcTagger() override;

    void Init() override;
    void OnEngineInitialized() override;
    void OnDrawMenu() override;
    void OnDrawUI(bool p_HasFocus) override;
    void OnDraw3D(IRenderer* p_Renderer) override;

    // One saved tag.
    struct Tag {
        std::string key;        // "e:<entity id>" (stable for the same scene), or "r:<repository id>"
        std::string entityId;   // 16 hex
        std::string repoId;     // repository GUID of the NPC (may be empty)
        std::string name;       // actor name, e.g. "Sofia Rossi"
        std::string outfit;     // outfit common name
        std::string label;      // text shown in game (defaults to the name)
        std::string note;
        int color = 0;          // index into the colour palette (used when the NPC has no group)
        std::vector<std::string> groups;  // group names, e.g. "guards", "vip"; the first group's colour wins
        std::string taggedAt;   // local time
        std::string session;    // session stamp the tag was made in
        SVector3 lastPos {};
        bool hasPos = false;
    };

    struct GroupDef {
        std::string name;
        int color = 0;
        bool show = true;       // false hides the labels of NPCs whose groups are all hidden
    };

    struct Level {
        std::string scene;      // scene resource path (lower case), the key
        std::string display;    // friendly name, e.g. "Sapienza (mission01)"
        std::vector<Tag> tags;
    };

    // What the render thread draws (rebuilt every game frame).
    struct Marker {
        std::string text;
        std::string groups;     // "guards, vip"
        SVector3 head {};
        SVector3 bmin {}, bmax {};
        SMatrix transform {};
        int color = 0;
        float dist = 0.f;
        bool alive = true;
        bool aimed = false;
        bool highlight = false; // wears the highlighted outfit
    };

    // Highlight (highlight.json, written by Outfit Studio, or the "highlight" command): every NPC wearing this outfit
    // kit (and charset / variation; -1 = any) gets a label and a box, tagged or not.
    struct Highlight {
        bool on = false;
        std::string kit;        // ZGlobalOutfitKit common name, e.g. Paris_Guard_Security_M_HPA903 (case-insensitive)
        int charset = -1;
        int variation = -1;
        std::string label;      // text over their heads ("" = kit + charset / variation)
        int color = 4;          // palette index
    };

    // One row of the "All NPCs" list (rebuilt about 4x a second).
    struct ActorRow {
        std::string key, name, outfit, entityId, repoId;
        float dist = 0.f;
        bool tagged = false;
        bool alive = true;
        bool female = false;
        int type = 0;
        int charset = -1, variation = -1;   // the actor's outfit charset index and variation index
    };

    struct SessionEvent {
        std::string time, action, level, name, key;
    };

private:
    void OnFrameUpdate(const SGameUpdateEvent& p_UpdateEvent);
    void OnAlwaysUpdate(const SGameUpdateEvent& p_UpdateEvent);

    DECLARE_PLUGIN_DETOUR(NpcTagger, void, OnClearScene, ZEntitySceneContext* th, bool p_FullyUnloadScene);
    DECLARE_PLUGIN_DETOUR(NpcTagger, void, OnSetGameState, ZLevelManager* th, ZLevelManager::EGameState p_State);

    // game thread
    void BuildSnapshot();
    ZActor* PickAimedActor(float* p_OutAngle = nullptr);
    ZActor* PickActorOnRay(const SVector3& p_From, const SVector3& p_Dir);
    ZActor* FindActorByKey(const std::string& p_Key);
    bool ToggleTag(ZActor* p_Actor, const std::string& p_Why);
    bool TagActor(ZActor* p_Actor, const std::string& p_Why);
    bool UntagKey(const std::string& p_Key, const std::string& p_Why);
    void RunCommands();
    void CheckHighlightFile();
    void WriteHighlightStatus();
    int TagMatches(const std::string& p_Group);
    void RunCommand(const std::string& p_Line);
    void LoadAutoCfg();
    void AutoTick();
    void WriteAutoDone(const std::string& p_Status, const std::string& p_Msg);

    // shared (lock m_Mutex)
    Level& CurrentLevelLocked();
    Tag* FindTagLocked(const std::string& p_Key);
    void SaveLocked();
    void SaveSessionLocked();
    void LoadTags(bool p_Replace = false);
    void CheckFileChanged();
    GroupDef* FindGroupLocked(const std::string& p_Name);
    GroupDef& EnsureGroupLocked(const std::string& p_Name);
    int TagColorLocked(const Tag& p_Tag);
    bool TagVisibleLocked(const Tag& p_Tag);
    void ApplyGroupEditLocked(Tag& p_Tag, const std::string& p_Csv);

    // render thread
    void DrawLabels();
    void DrawWindow();

private:
    std::mutex m_Mutex;
    std::map<std::string, Level> m_Levels;      // by scene
    std::string m_Scene;                         // current scene (lower case), "" when none
    std::vector<Marker> m_Markers;
    std::vector<ActorRow> m_Rows;
    std::vector<SessionEvent> m_Session;
    std::vector<GroupDef> m_Groups;
    std::string m_ActiveGroup;                   // new tags go into this group ("" = none)
    Highlight m_Highlight;
    std::filesystem::file_time_type m_HighlightTime {};   // highlight.json time when last read
    std::vector<std::string> m_HighlightKeys;    // actors matching the highlight (last snapshot)
    std::string m_HighlightStatus;               // highlight_status.json text (rebuilt with the rows)
    std::string m_HighlightStatusWritten;
    bool m_PendingTagMatches = false;
    std::string m_PendingTagMatchesGroup;
    char m_HlGroup[48] = {};
    std::filesystem::file_time_type m_FileTime {};  // tags.json time after our last load / save
    bool m_PendingReload = false;
    std::string m_SessionStamp;
    SVector3 m_PlayerPos {};
    bool m_HasPlayer = false;
    bool m_LevelPlaying = false;

    // pending requests from the render thread (handled on the game thread)
    std::vector<std::string> m_PendingToggleKeys;
    std::vector<std::string> m_PendingUntagKeys;
    bool m_PendingClick = false;
    SVector3 m_ClickFrom {}, m_ClickDir {};

    // settings (persisted in mods.ini [npctagger])
    bool m_ShowWindow = false;
    bool m_ShowLabels = true;
    bool m_ShowBoxes = true;
    bool m_ShowDistance = true;
    bool m_ShowAimHint = true;
    bool m_ClickToTag = false;
    bool m_HotkeysEnabled = true;
    float m_MaxLabelDistance = 150.f;
    float m_AimConeDeg = 6.f;
    int m_NextColor = 0;

    // hotkeys
    bool m_WasTagKeyDown = false;
    bool m_WasLabelKeyDown = false;
    bool m_WasMouseDown = false;
    int m_TagKey = 0x78;    // VK_F9
    int m_LabelKey = 0x79;  // VK_F10

    // UI state (render thread only)
    char m_Filter[64] = {};
    std::string m_EditKey;
    char m_EditLabel[96] = {};
    char m_EditNote[160] = {};
    char m_EditGroups[200] = {};
    char m_NewGroup[48] = {};
    std::string m_GroupFilter = "*";            // "*" all, "" ungrouped, else a group name
    std::string m_Toast;
    std::chrono::steady_clock::time_point m_ToastUntil {};
    std::string m_AimedKey;

    int m_Frame = 0;

    // autotest
    enum class AutoState { Off, WaitMenu, WaitLevel, Settle, Done };
    AutoState m_AutoState = AutoState::Off;
    std::chrono::steady_clock::time_point m_AutoT0 {};
    std::string m_AutoScene = "keys";
    double m_AutoSettle = 8.0, m_AutoMenuWait = 6.0, m_AutoLoadTimeout = 300.0;
    float m_AutoRadius = 30.f;
    int m_AutoCount = 3;
    bool m_AutoClear = false;
};

DECLARE_ZHM_PLUGIN(NpcTagger)
