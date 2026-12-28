#include "NpcTagger.h"

#include <Windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include <simdjson.h>

#include "Functions.h"
#include "Globals.h"
#include "Hooks.h"
#include "Logging.h"

#include <Glacier/ZActor.h>
#include <Glacier/ZCameraEntity.h>
#include <Glacier/ZCollision.h>
#include <Glacier/ZEntity.h>
#include <Glacier/ZGameLoopManager.h>
#include <Glacier/ZHitman5.h>
#include <Glacier/ZModule.h>
#include <Glacier/ZOutfit.h>
#include <Glacier/ZRepository.h>
#include <Glacier/ZSpatialEntity.h>
#include <Glacier/EntityFactory.h>
#include <Glacier/Reflection.h>
#include <Glacier/ZResourceID.h>
#include <Glacier/ZHM5BaseCharacter.h>

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------- helpers

static std::mutex g_FileMutex;

static const ImU32 c_Palette[] = {
    IM_COL32(255, 196, 0, 255),   // amber
    IM_COL32(0, 200, 255, 255),   // cyan
    IM_COL32(255, 80, 120, 255),  // pink
    IM_COL32(120, 230, 90, 255),  // green
    IM_COL32(190, 120, 255, 255), // violet
    IM_COL32(255, 140, 60, 255),  // orange
};
static constexpr int c_PaletteSize = static_cast<int>(sizeof(c_Palette) / sizeof(c_Palette[0]));
static const char* c_PaletteNames[] = { "Amber", "Cyan", "Pink", "Green", "Violet", "Orange" };

static SVector4 PaletteVec(int p_Index, float p_Alpha = 1.f) {
    const ImU32 c = c_Palette[((p_Index % c_PaletteSize) + c_PaletteSize) % c_PaletteSize];
    return SVector4(
        static_cast<float>(c & 0xFF) / 255.f, static_cast<float>((c >> 8) & 0xFF) / 255.f,
        static_cast<float>((c >> 16) & 0xFF) / 255.f, p_Alpha
    );
}

static ImU32 PaletteCol(int p_Index, int p_Alpha = 255) {
    const ImU32 c = c_Palette[((p_Index % c_PaletteSize) + c_PaletteSize) % c_PaletteSize];
    return (c & 0x00FFFFFF) | (static_cast<ImU32>(p_Alpha) << 24);
}

static std::string Str(const ZString& z) { return std::string(z.c_str(), z.size()); }

static std::string Lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

static std::string Esc(const std::string& p_In) {
    std::string s_Out;
    s_Out.reserve(p_In.size() + 8);
    for (char c : p_In) {
        if (c == '"' || c == '\\') { s_Out += '\\'; s_Out += c; }
        else if (c == '\n') s_Out += "\\n";
        else if (c == '\t') s_Out += "\\t";
        else if (static_cast<unsigned char>(c) < 0x20) s_Out += ' ';
        else s_Out += c;
    }
    return s_Out;
}

static std::string Hex16(uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof(b), "%016llx", static_cast<unsigned long long>(v));
    return b;
}

static std::string FmtF(float v, int p_Digits = 2) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.*f", p_Digits, v);
    return b;
}

static std::string NowStr(const char* p_Fmt = "%Y-%m-%d %H:%M:%S") {
    const auto s_Now = std::time(nullptr);
    std::tm s_Tm {};
    localtime_s(&s_Tm, &s_Now);
    char b[40] = {};
    std::strftime(b, sizeof(b), p_Fmt, &s_Tm);
    return b;
}

static double Since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

// <game>\Retail\NpcTagger (next to HITMAN3.exe), independent of the working directory.
static fs::path OutDir() {
    static fs::path s_Dir;
    if (s_Dir.empty()) {
        char s_Path[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, s_Path, MAX_PATH);
        s_Dir = fs::path(s_Path).parent_path() / "NpcTagger";
        std::error_code ec;
        fs::create_directories(s_Dir / "sessions", ec);
    }
    return s_Dir;
}

static void Trace(const std::string& p_Msg) {
    std::lock_guard<std::mutex> s_L(g_FileMutex);
    std::ofstream(OutDir() / "trace.txt", std::ios::app) << NowStr("%H:%M:%S") << "  " << p_Msg << "\n";
}

static void Result(const std::string& p_Cmd, bool p_Ok, const std::string& p_Msg, const std::string& p_Data = "") {
    {
        std::lock_guard<std::mutex> s_L(g_FileMutex);
        std::ofstream s_Out(OutDir() / "results.jsonl", std::ios::app);
        s_Out << "{\"time\":\"" << NowStr() << "\",\"cmd\":\"" << Esc(p_Cmd) << "\",\"ok\":" << (p_Ok ? "true" : "false")
              << ",\"msg\":\"" << Esc(p_Msg) << "\"";
        if (!p_Data.empty()) s_Out << ",\"data\":" << p_Data;
        s_Out << "}\n";
    }
    Trace(std::string(p_Ok ? "OK   " : "FAIL ") + p_Cmd + " -> " + p_Msg);
}

// Writes p_Text to p_File via a temp file, so a crash mid-write never leaves a half file.
static bool WriteFileAtomic(const fs::path& p_File, const std::string& p_Text) {
    const fs::path s_Tmp = p_File.string() + ".tmp";
    {
        std::ofstream s_Out(s_Tmp, std::ios::binary | std::ios::trunc);
        if (!s_Out) return false;
        s_Out << p_Text;
        if (!s_Out) return false;
    }
    std::error_code ec;
    fs::rename(s_Tmp, p_File, ec);
    if (ec) {
        fs::copy_file(s_Tmp, p_File, fs::copy_options::overwrite_existing, ec);
        fs::remove(s_Tmp, ec);
    }
    return !ec;
}

static bool IsMenuScene(const std::string& p_Scene) {
    return p_Scene.empty() || p_Scene.find("frontend") != std::string::npos || p_Scene.find("boot") != std::string::npos;
}

static std::string CurrentSceneRaw() {
    if (!Globals::Hitman5Module) return "";
    ZEntitySceneContext* c = Globals::Hitman5Module->m_pEntitySceneContext;
    return c ? Lower(Str(c->m_SceneInitParameters.m_SceneResource)) : "";
}

// "assembly:/_pro/scenes/missions/coastaltown/mission01.entity" -> "Sapienza (mission01)"
static std::string LevelDisplayName(const std::string& p_Scene) {
    static const std::pair<const char*, const char*> c_Map[] = {
        { "thefacility", "ICA Facility" }, { "polarbear", "ICA Facility" }, { "paris", "Paris" },
        { "coastaltown", "Sapienza" }, { "marrakesh", "Marrakesh" }, { "bangkok", "Bangkok" },
        { "colorado", "Colorado" }, { "hokkaido", "Hokkaido" }, { "sheep", "Hawke's Bay" }, { "miami", "Miami" },
        { "colombia", "Santa Fortuna" }, { "mumbai", "Mumbai" }, { "skunk", "Whittleton Creek" },
        { "theark", "Isle of Sgail" }, { "greedy", "New York" }, { "opulent", "Haven Island" },
        { "golden", "Dubai" }, { "ancestral", "Dartmoor" }, { "edgy", "Berlin" }, { "wet", "Chongqing" },
        { "elegant", "Mendoza" }, { "trapped", "Carpathian Mountains" }, { "rocky", "Ambrose Island" },
    };
    std::string s_Code, s_Stem;
    const size_t m = p_Scene.find("/missions/");
    if (m != std::string::npos) {
        const size_t a = m + 10;
        const size_t b = p_Scene.find('/', a);
        s_Code = p_Scene.substr(a, b == std::string::npos ? std::string::npos : b - a);
    }
    std::string s_Base = p_Scene.substr(p_Scene.find_last_of('/') + 1);
    s_Stem = s_Base.substr(0, s_Base.find_first_of(".]?"));
    for (const auto& [s_K, s_V] : c_Map) {
        if (s_Code == s_K) return std::string(s_V) + " (" + s_Stem + ")";
    }
    if (!s_Code.empty()) return s_Code + " (" + s_Stem + ")";
    return s_Stem.empty() ? p_Scene : s_Stem;
}

struct ActorId {
    std::string key, entityId, repoId, name, outfit;
    bool female = false;
    int type = 0;
    int charset = -1, variation = -1;
};

static ZEntityRef ActorRef(ZActor* a) {
    ZEntityRef s_Ref;
    a->GetID(s_Ref);
    return s_Ref;
}

static ActorId Identify(ZActor* a) {
    ActorId s_Id;
    const ZEntityRef s_Ref = ActorRef(a);
    uint64_t s_Ent = 0;
    if (auto* e = s_Ref.GetEntity(); e && e->GetType()) s_Ent = e->GetType()->m_nEntityID;
    s_Id.entityId = Hex16(s_Ent);
    if (auto* s_Repo = s_Ref.QueryInterface<ZRepositoryItemEntity>()) s_Id.repoId = Lower(Str(s_Repo->m_sId.ToString()));
    s_Id.name = Str(a->m_sActorName);
    if (const ZGlobalOutfitKit* k = a->m_rOutfit.m_pInterfaceRef) {
        s_Id.outfit = Str(k->m_sCommonName);
        s_Id.female = k->m_bIsFemale;
        s_Id.type = static_cast<int>(k->m_eActorType);
    }
    s_Id.charset = a->m_nOutfitCharset;
    s_Id.variation = a->m_nOutfitVariation;
    s_Id.key = s_Ent ? "e:" + s_Id.entityId : "r:" + s_Id.repoId;
    return s_Id;
}

// Cheap key (entity id only) for the per-frame pass; same value as Identify().key when the entity id is known.
static std::string KeyOf(ZActor* a) {
    const ZEntityRef s_Ref = ActorRef(a);
    uint64_t s_Ent = 0;
    if (auto* e = s_Ref.GetEntity(); e && e->GetType()) s_Ent = e->GetType()->m_nEntityID;
    if (s_Ent) return "e:" + Hex16(s_Ent);
    return Identify(a).key;
}

// Does the actor wear the highlighted outfit? Kit by common name, then charset / variation when set (>= 0).
static bool HighlightMatch(ZActor* a, const NpcTagger::Highlight& h) {
    if (!h.on || h.kit.empty()) return false;
    const ZGlobalOutfitKit* k = a->m_rOutfit.m_pInterfaceRef;
    if (!k || Lower(Str(k->m_sCommonName)) != Lower(h.kit)) return false;
    if (h.charset >= 0 && a->m_nOutfitCharset != h.charset) return false;
    if (h.variation >= 0 && a->m_nOutfitVariation != h.variation) return false;
    return true;
}

static std::string HighlightLabel(const NpcTagger::Highlight& h) {
    if (!h.label.empty()) return h.label;
    std::string s = h.kit;
    if (h.charset >= 0) s += "  c" + std::to_string(h.charset);
    if (h.variation >= 0) s += " v" + std::to_string(h.variation);
    return s;
}

// World transform + local bounds of the actor; head = top centre of the bounds.
static bool ActorBounds(ZActor* a, SMatrix& p_Transform, SVector3& p_Min, SVector3& p_Max, SVector3& p_Head) {
    const ZEntityRef s_Ref = ActorRef(a);
    auto* s_Sp = s_Ref.QueryInterface<ZSpatialEntity>();
    if (!s_Sp) return false;
    p_Transform = s_Sp->GetObjectToWorldMatrix();
    float4 s_Min, s_Max;
    s_Sp->CalculateBounds(s_Min, s_Max, 1, 0);
    p_Min = SVector3(s_Min.x, s_Min.y, s_Min.z);
    p_Max = SVector3(s_Max.x, s_Max.y, s_Max.z);
    const float4 s_Center = (s_Min + s_Max) * 0.5f;
    const float4 s_Ext = (s_Max - s_Min) * 0.5f;
    float4 s_Top = s_Center + float4(0.f, 0.f, s_Ext.z, 0.f);
    s_Top.w = 1.f;
    const float4 s_W = p_Transform * s_Top;
    p_Head = SVector3(s_W.x, s_W.y, s_W.z + 0.25f);
    return true;
}

static SVector3 ActorPos(ZActor* a) {
    const ZEntityRef s_Ref = ActorRef(a);
    auto* s_Sp = s_Ref.QueryInterface<ZSpatialEntity>();
    if (!s_Sp) return {};
    const auto t = s_Sp->GetObjectToWorldMatrix().Trans;
    return SVector3(t.x, t.y, t.z);
}

static float Dist(const SVector3& a, const SVector3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

template <typename F>
static void ForEachActor(F p_Fn) {
    if (!Globals::ActorManager || !Globals::NextActorId) return;
    const int n = std::min<int>(*Globals::NextActorId, 500);
    for (int i = 0; i < n; ++i) {
        ZActor* a = Globals::ActorManager->m_activatedActors[i].m_pInterfaceRef;
        if (a) p_Fn(a);
    }
}

static bool PlayerPos(SVector3& p_Out) {
    auto s_Player = SDK()->GetLocalPlayer();
    if (!s_Player) return false;
    auto* s_Sp = s_Player.m_entityRef.QueryInterface<ZSpatialEntity>();
    if (!s_Sp) return false;
    const auto t = s_Sp->GetObjectToWorldMatrix().Trans;
    p_Out = SVector3(t.x, t.y, t.z);
    return true;
}

static bool CameraRay(SVector3& p_From, SVector3& p_Dir) {
    const auto s_Cam = Functions::GetCurrentCamera->Call();
    if (!s_Cam) return false;
    const SMatrix m = s_Cam->GetObjectToWorldMatrix();
    p_From = SVector3(m.Trans.x, m.Trans.y, m.Trans.z);
    SVector3 d(-m.ZAxis.x, -m.ZAxis.y, -m.ZAxis.z); // camera looks down -Z
    const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (l < 1e-5f) return false;
    p_Dir = SVector3(d.x / l, d.y / l, d.z / l);
    return true;
}

// ---------------------------------------------------------------- plugin lifecycle

NpcTagger::~NpcTagger() {
    const ZMemberDelegate<NpcTagger, void(const SGameUpdateEvent&)> s_D(this, &NpcTagger::OnFrameUpdate);
    Globals::GameLoopManager->UnregisterFrameUpdate(s_D, 0, EUpdateMode::eUpdatePlayMode);
    const ZMemberDelegate<NpcTagger, void(const SGameUpdateEvent&)> s_A(this, &NpcTagger::OnAlwaysUpdate);
    Globals::GameLoopManager->UnregisterFrameUpdate(s_A, 0, EUpdateMode::eUpdateAlways);
}

void NpcTagger::Init() {
    Hooks::ZEntitySceneContext_ClearScene->AddDetour(this, &NpcTagger::OnClearScene);
    Hooks::ZLevelManager_SetGameState->AddDetour(this, &NpcTagger::OnSetGameState);

    m_SessionStamp = NowStr("%Y%m%d-%H%M%S");
    m_ShowLabels = GetSettingBool("npctagger", "show_labels", true);
    m_ShowBoxes = GetSettingBool("npctagger", "show_boxes", true);
    m_ShowDistance = GetSettingBool("npctagger", "show_distance", true);
    m_ShowAimHint = GetSettingBool("npctagger", "show_aim_hint", true);
    m_HotkeysEnabled = GetSettingBool("npctagger", "hotkeys", true);
    m_MaxLabelDistance = static_cast<float>(GetSettingDouble("npctagger", "max_label_distance", 150.0));
    m_AimConeDeg = static_cast<float>(GetSettingDouble("npctagger", "aim_cone_deg", 6.0));
    m_TagKey = static_cast<int>(GetSettingInt("npctagger", "tag_key", 0x78));     // F9
    m_LabelKey = static_cast<int>(GetSettingInt("npctagger", "label_key", 0x79)); // F10

    LoadTags();
    LoadAutoCfg();
}

void NpcTagger::OnEngineInitialized() {
    const ZMemberDelegate<NpcTagger, void(const SGameUpdateEvent&)> s_D(this, &NpcTagger::OnFrameUpdate);
    Globals::GameLoopManager->RegisterFrameUpdate(s_D, 0, EUpdateMode::eUpdatePlayMode);
    const ZMemberDelegate<NpcTagger, void(const SGameUpdateEvent&)> s_A(this, &NpcTagger::OnAlwaysUpdate);
    Globals::GameLoopManager->RegisterFrameUpdate(s_A, 0, EUpdateMode::eUpdateAlways);
    Trace("ready (session " + m_SessionStamp + "); F9 = tag/untag aimed NPC, F10 = labels on/off");
    Logger::Info("[NpcTagger] Ready. F9 = tag/untag the NPC you look at, F10 = labels on/off.");
}

DEFINE_PLUGIN_DETOUR(NpcTagger, void, OnClearScene, ZEntitySceneContext* th, bool p_FullyUnloadScene) {
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        m_LevelPlaying = false;
        m_Scene.clear();
        m_Markers.clear();
        m_Rows.clear();
        m_PendingToggleKeys.clear();
        m_PendingUntagKeys.clear();
        m_PendingClick = false;
    }
    Trace(std::string("ClearScene fullyUnload=") + (p_FullyUnloadScene ? "1" : "0"));
    return HookResult<void>(HookAction::Continue());
}

DEFINE_PLUGIN_DETOUR(NpcTagger, void, OnSetGameState, ZLevelManager* th, ZLevelManager::EGameState p_State) {
    if (p_State == ZLevelManager::EGameState::EGS_Playing) {
        const std::string s_Scene = CurrentSceneRaw();
        std::lock_guard<std::mutex> s_L(m_Mutex);
        m_LevelPlaying = true;
        m_Scene = IsMenuScene(s_Scene) ? "" : s_Scene;
        if (!m_Scene.empty()) {
            Level& lv = CurrentLevelLocked();
            Trace("level playing: " + lv.display + " [" + m_Scene + "], " + std::to_string(lv.tags.size()) + " saved tag(s)");
        }
    }
    return HookResult<void>(HookAction::Continue());
}

// ---------------------------------------------------------------- data

NpcTagger::Level& NpcTagger::CurrentLevelLocked() {
    Level& lv = m_Levels[m_Scene];
    if (lv.scene.empty()) {
        lv.scene = m_Scene;
        lv.display = LevelDisplayName(m_Scene);
    }
    return lv;
}

NpcTagger::Tag* NpcTagger::FindTagLocked(const std::string& p_Key) {
    if (m_Scene.empty()) return nullptr;
    auto it = m_Levels.find(m_Scene);
    if (it == m_Levels.end()) return nullptr;
    for (Tag& t : it->second.tags) if (t.key == p_Key) return &t;
    return nullptr;
}

static std::string TagJson(const NpcTagger::Tag& t, const std::string& p_Indent) {
    std::string j = p_Indent + "{\"key\":\"" + Esc(t.key) + "\",\"entity_id\":\"" + Esc(t.entityId) + "\",\"repo_id\":\"" +
                    Esc(t.repoId) + "\",\"name\":\"" + Esc(t.name) + "\",\"outfit\":\"" + Esc(t.outfit) +
                    "\",\"label\":\"" + Esc(t.label) + "\",\"note\":\"" + Esc(t.note) + "\",\"color\":" +
                    std::to_string(t.color) + ",\"tagged_at\":\"" + Esc(t.taggedAt) + "\",\"session\":\"" + Esc(t.session) + "\"";
    j += ",\"groups\":[";
    for (size_t i = 0; i < t.groups.size(); ++i) j += (i ? ",\"" : "\"") + Esc(t.groups[i]) + "\"";
    j += "]";
    if (t.hasPos) j += ",\"last_pos\":[" + FmtF(t.lastPos.x) + "," + FmtF(t.lastPos.y) + "," + FmtF(t.lastPos.z) + "]";
    return j + "}";
}

void NpcTagger::SaveLocked() {
    std::string j = "{\n  \"version\": 2,\n  \"saved\": \"" + NowStr() + "\",\n  \"groups\": [\n";
    for (size_t i = 0; i < m_Groups.size(); ++i) {
        const GroupDef& g = m_Groups[i];
        j += "    {\"name\":\"" + Esc(g.name) + "\",\"color\":" + std::to_string(g.color) + ",\"show\":" + (g.show ? "true" : "false") + "}";
        j += i + 1 < m_Groups.size() ? ",\n" : "\n";
    }
    j += "  ],\n  \"levels\": [\n";
    bool s_FirstLevel = true;
    for (const auto& [s_Scene, lv] : m_Levels) {
        if (lv.tags.empty() || s_Scene.empty()) continue;
        if (!s_FirstLevel) j += ",\n";
        s_FirstLevel = false;
        j += "    {\"scene\":\"" + Esc(lv.scene) + "\",\"level\":\"" + Esc(lv.display) + "\",\"npcs\":[\n";
        for (size_t i = 0; i < lv.tags.size(); ++i) {
            j += TagJson(lv.tags[i], "      ");
            j += i + 1 < lv.tags.size() ? ",\n" : "\n";
        }
        j += "    ]}";
    }
    j += "\n  ]\n}\n";
    std::lock_guard<std::mutex> s_L(g_FileMutex);
    if (!WriteFileAtomic(OutDir() / "tags.json", j)) Logger::Error("[NpcTagger] Could not write tags.json");
    std::error_code ec;
    m_FileTime = fs::last_write_time(OutDir() / "tags.json", ec);
}

void NpcTagger::SaveSessionLocked() {
    std::string j = "{\n  \"session\": \"" + m_SessionStamp + "\",\n  \"updated\": \"" + NowStr() + "\",\n  \"events\": [\n";
    for (size_t i = 0; i < m_Session.size(); ++i) {
        const auto& e = m_Session[i];
        j += "    {\"time\":\"" + Esc(e.time) + "\",\"action\":\"" + Esc(e.action) + "\",\"level\":\"" + Esc(e.level) +
             "\",\"name\":\"" + Esc(e.name) + "\",\"key\":\"" + Esc(e.key) + "\"}";
        j += i + 1 < m_Session.size() ? ",\n" : "\n";
    }
    j += "  ],\n  \"tagged_this_session\": [\n";
    bool s_First = true;
    for (const auto& [s_Scene, lv] : m_Levels) {
        for (const Tag& t : lv.tags) {
            if (t.session != m_SessionStamp) continue;
            if (!s_First) j += ",\n";
            s_First = false;
            j += "    {\"level\":\"" + Esc(lv.display) + "\",\"scene\":\"" + Esc(lv.scene) + "\",\"npc\":" + TagJson(t, "") + "}";
        }
    }
    j += "\n  ]\n}\n";
    std::lock_guard<std::mutex> s_L(g_FileMutex);
    WriteFileAtomic(OutDir() / "sessions" / ("session-" + m_SessionStamp + ".json"), j);
}

void NpcTagger::LoadTags(bool p_Replace) {
    const fs::path s_File = OutDir() / "tags.json";
    std::error_code ec;
    if (!fs::exists(s_File, ec)) { Trace("no tags.json yet"); return; }
    int s_Count = 0;
    const auto s_Time = fs::last_write_time(s_File, ec);
    std::map<std::string, Level> s_OldLevels;
    std::vector<GroupDef> s_OldGroups;
    try {
        simdjson::dom::parser s_Parser;
        simdjson::dom::element s_Doc = s_Parser.load(s_File.string());
        std::lock_guard<std::mutex> s_L(m_Mutex);
        if (p_Replace) {
            s_OldLevels = m_Levels;
            s_OldGroups = m_Groups;
            m_Levels.clear();
            m_Groups.clear();
        }
        simdjson::dom::array s_Groups;
        if (!s_Doc["groups"].get(s_Groups)) {
            for (simdjson::dom::element g : s_Groups) {
                std::string_view v;
                if (g.get(v) == simdjson::SUCCESS) { EnsureGroupLocked(Trim(std::string(v))); continue; }  // "groups": ["a", "b"]
                if (g["name"].get(v)) continue;
                GroupDef& d = EnsureGroupLocked(Trim(std::string(v)));
                int64_t c = 0;
                if (!g["color"].get(c)) d.color = static_cast<int>(c);
                bool b = true;
                if (!g["show"].get(b)) d.show = b;
            }
        }
        for (simdjson::dom::element s_Lv : s_Doc["levels"].get_array()) {
            Level lv;
            lv.scene = std::string(std::string_view(s_Lv["scene"].get_string()));
            std::string_view s_Disp;
            lv.display = s_Lv["level"].get(s_Disp) ? LevelDisplayName(lv.scene) : std::string(s_Disp);
            for (simdjson::dom::element n : s_Lv["npcs"].get_array()) {
                Tag t;
                auto S = [&](const char* k) {
                    std::string_view v;
                    return n[k].get(v) ? std::string() : std::string(v);
                };
                t.key = S("key");
                t.entityId = S("entity_id");
                t.repoId = S("repo_id");
                t.name = S("name");
                t.outfit = S("outfit");
                t.label = S("label");
                t.note = S("note");
                t.taggedAt = S("tagged_at");
                t.session = S("session");
                int64_t c = 0;
                if (!n["color"].get(c)) t.color = static_cast<int>(c);
                simdjson::dom::array p;
                if (!n["last_pos"].get(p) && p.size() == 3) {
                    double x = 0, y = 0, z = 0;
                    auto it = p.begin();
                    (*it).get(x); ++it; (*it).get(y); ++it; (*it).get(z);
                    t.lastPos = SVector3(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z));
                    t.hasPos = true;
                }
                // "groups": ["a", "b"] or "group": "a" (handy for hand edits)
                std::string s_Csv = S("group");
                simdjson::dom::array s_G;
                if (!n["groups"].get(s_G)) {
                    for (simdjson::dom::element g : s_G) {
                        std::string_view v;
                        if (!g.get(v)) s_Csv += "," + std::string(v);
                    }
                }
                ApplyGroupEditLocked(t, s_Csv);
                if (t.key.empty()) continue;
                lv.tags.push_back(t);
                ++s_Count;
            }
            if (!lv.scene.empty()) m_Levels[lv.scene] = lv;
        }
        m_NextColor = s_Count;
        m_FileTime = s_Time;
        if (!m_ActiveGroup.empty() && !FindGroupLocked(m_ActiveGroup)) m_ActiveGroup.clear();
    }
    catch (const std::exception& e) {
        {
            std::lock_guard<std::mutex> s_L(m_Mutex);
            if (p_Replace) { m_Levels = s_OldLevels; m_Groups = s_OldGroups; }   // keep what we had
            m_FileTime = s_Time;   // don't retry this version every second
            m_Toast = "tags.json has an error - kept the old tags (see trace.txt)";
            m_ToastUntil = Clock::now() + std::chrono::seconds(4);
        }
        Trace(std::string("tags.json could not be read: ") + e.what());
        Logger::Error("[NpcTagger] tags.json could not be read: {}", e.what());
        // keep a copy so the next save does not silently lose it
        fs::copy_file(s_File, OutDir() / ("tags.unreadable-" + NowStr("%Y%m%d-%H%M%S") + ".json"), ec);
        return;
    }
    Trace(std::string(p_Replace ? "reloaded " : "loaded ") + std::to_string(s_Count) + " tag(s) in " + std::to_string(m_Levels.size()) +
          " level(s), " + std::to_string(m_Groups.size()) + " group(s) from tags.json");
    if (p_Replace) {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        m_Toast = "tags.json reloaded (" + std::to_string(s_Count) + " tags)";
        m_ToastUntil = Clock::now() + std::chrono::seconds(2);
    }
}

// tags.json edited outside the game (or the Reload button): reload it. Checked about once a second.
void NpcTagger::CheckFileChanged() {
    bool s_Force;
    fs::file_time_type s_Known;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Force = m_PendingReload;
        m_PendingReload = false;
        s_Known = m_FileTime;
    }
    std::error_code ec;
    const fs::path s_File = OutDir() / "tags.json";
    if (!fs::exists(s_File, ec)) return;
    const auto s_Now = fs::last_write_time(s_File, ec);
    if (ec) return;
    if (!s_Force && (s_Now == s_Known || s_Known == fs::file_time_type {})) {
        if (s_Known == fs::file_time_type {}) { std::lock_guard<std::mutex> s_L(m_Mutex); m_FileTime = s_Now; }
        return;
    }
    // let an editor finish writing
    if (!s_Force && std::chrono::duration_cast<std::chrono::milliseconds>(fs::file_time_type::clock::now() - s_Now).count() < 500) return;
    Trace(s_Force ? "reload requested" : "tags.json changed on disk, reloading");
    LoadTags(true);
}

NpcTagger::GroupDef* NpcTagger::FindGroupLocked(const std::string& p_Name) {
    const std::string l = Lower(p_Name);
    for (GroupDef& g : m_Groups) if (Lower(g.name) == l) return &g;
    return nullptr;
}

NpcTagger::GroupDef& NpcTagger::EnsureGroupLocked(const std::string& p_Name) {
    if (GroupDef* g = FindGroupLocked(p_Name)) return *g;
    GroupDef g;
    g.name = p_Name;
    g.color = static_cast<int>(m_Groups.size()) % c_PaletteSize;
    m_Groups.push_back(g);
    return m_Groups.back();
}

int NpcTagger::TagColorLocked(const Tag& p_Tag) {
    for (const std::string& n : p_Tag.groups) if (GroupDef* g = FindGroupLocked(n)) return g->color;
    return p_Tag.color;
}

bool NpcTagger::TagVisibleLocked(const Tag& p_Tag) {
    if (p_Tag.groups.empty()) return true;
    for (const std::string& n : p_Tag.groups) { GroupDef* g = FindGroupLocked(n); if (!g || g->show) return true; }
    return false;
}

// "guards, vip ,guards" -> groups [guards, vip] (case-insensitive de-dupe, keeps the existing spelling of a group)
void NpcTagger::ApplyGroupEditLocked(Tag& p_Tag, const std::string& p_Csv) {
    std::vector<std::string> s_Out;
    std::stringstream ss(p_Csv);
    std::string s_Item;
    while (std::getline(ss, s_Item, ',')) {
        s_Item = Trim(s_Item);
        if (s_Item.empty() || s_Item.size() > 40) continue;
        const std::string s_Name = EnsureGroupLocked(s_Item).name;
        bool s_Dup = false;
        for (const auto& x : s_Out) if (Lower(x) == Lower(s_Name)) s_Dup = true;
        if (!s_Dup) s_Out.push_back(s_Name);
    }
    p_Tag.groups = s_Out;
}

// ---------------------------------------------------------------- tagging (game thread)

ZActor* NpcTagger::FindActorByKey(const std::string& p_Key) {
    ZActor* s_Found = nullptr;
    ForEachActor([&](ZActor* a) { if (!s_Found && KeyOf(a) == p_Key) s_Found = a; });
    return s_Found;
}

bool NpcTagger::TagActor(ZActor* p_Actor, const std::string& p_Why) {
    if (!p_Actor) return false;
    const ActorId id = Identify(p_Actor);
    std::lock_guard<std::mutex> s_L(m_Mutex);
    if (m_Scene.empty()) return false;
    if (FindTagLocked(id.key)) return false;
    Level& lv = CurrentLevelLocked();
    Tag t;
    t.key = id.key;
    t.entityId = id.entityId;
    t.repoId = id.repoId;
    t.name = id.name;
    t.outfit = id.outfit;
    t.label = id.name.empty() ? "NPC " + id.entityId.substr(10) : id.name;
    t.color = m_NextColor++ % c_PaletteSize;
    t.taggedAt = NowStr();
    t.session = m_SessionStamp;
    t.lastPos = ActorPos(p_Actor);
    t.hasPos = true;
    if (!m_ActiveGroup.empty()) ApplyGroupEditLocked(t, m_ActiveGroup);
    lv.tags.push_back(t);
    m_Session.push_back({ NowStr("%H:%M:%S"), "tag", lv.display, t.name, t.key });
    SaveLocked();
    SaveSessionLocked();
    m_Toast = "Tagged " + t.label;
    m_ToastUntil = Clock::now() + std::chrono::seconds(2);
    Trace("tag (" + p_Why + "): " + t.name + " " + t.key + " outfit=" + t.outfit + " in " + lv.display);
    return true;
}

bool NpcTagger::UntagKey(const std::string& p_Key, const std::string& p_Why) {
    std::lock_guard<std::mutex> s_L(m_Mutex);
    if (m_Scene.empty()) return false;
    Level& lv = CurrentLevelLocked();
    auto it = std::find_if(lv.tags.begin(), lv.tags.end(), [&](const Tag& t) { return t.key == p_Key; });
    if (it == lv.tags.end()) return false;
    m_Session.push_back({ NowStr("%H:%M:%S"), "untag", lv.display, it->name, it->key });
    m_Toast = "Untagged " + it->label;
    m_ToastUntil = Clock::now() + std::chrono::seconds(2);
    Trace("untag (" + p_Why + "): " + it->name + " " + it->key);
    lv.tags.erase(it);
    SaveLocked();
    SaveSessionLocked();
    return true;
}

bool NpcTagger::ToggleTag(ZActor* p_Actor, const std::string& p_Why) {
    if (!p_Actor) return false;
    const std::string s_Key = KeyOf(p_Actor);
    bool s_Tagged;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Tagged = FindTagLocked(s_Key) != nullptr;
    }
    return s_Tagged ? UntagKey(s_Key, p_Why) : TagActor(p_Actor, p_Why);
}

// The NPC closest to a ray, by angle (within the aim cone, up to 80 m). Uses the head and the body centre.
ZActor* NpcTagger::PickActorOnRay(const SVector3& p_From, const SVector3& p_Dir) {
    ZActor* s_Best = nullptr;
    float s_BestScore = 1e9f;
    const float s_Cone = std::cos(m_AimConeDeg * 3.14159265f / 180.f);
    ForEachActor([&](ZActor* a) {
        SMatrix m;
        SVector3 mn, mx, head;
        if (!ActorBounds(a, m, mn, mx, head)) return;
        const SVector3 s_Pos(m.Trans.x, m.Trans.y, m.Trans.z);
        const SVector3 s_Mid(s_Pos.x, s_Pos.y, (s_Pos.z + head.z) * 0.5f);
        for (const SVector3& p : { head, s_Mid }) {
            SVector3 v(p.x - p_From.x, p.y - p_From.y, p.z - p_From.z);
            const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
            if (l < 0.3f || l > 80.f) continue;
            const float c = (v.x * p_Dir.x + v.y * p_Dir.y + v.z * p_Dir.z) / l;
            if (c < s_Cone) continue;
            // smaller angle wins; slight preference for nearer NPCs when angles are close
            const float s_Score = std::acos(std::min(1.f, c)) + l * 0.0005f;
            if (s_Score < s_BestScore) { s_BestScore = s_Score; s_Best = a; }
        }
    });
    return s_Best;
}

// What the camera looks at: first a physics ray (hits the NPC's body if nothing is in front), then the aim cone.
ZActor* NpcTagger::PickAimedActor(float* p_OutAngle) {
    SVector3 s_From, s_Dir;
    if (!CameraRay(s_From, s_Dir)) return nullptr;
    if (Globals::CollisionManager && *Globals::CollisionManager) {
        ZRayQueryInput s_In {
            .m_vFrom = float4(s_From.x, s_From.y, s_From.z, 1.f),
            .m_vTo = float4(s_From.x + s_Dir.x * 80.f, s_From.y + s_Dir.y * 80.f, s_From.z + s_Dir.z * 80.f, 1.f),
        };
        ZRayQueryOutput s_Out {};
        if ((*Globals::CollisionManager)->RayCastClosestHit(s_In, &s_Out) && s_Out.m_pBlockingSpatialEntity.m_pInterfaceRef) {
            ZEntityRef e = s_Out.m_pBlockingSpatialEntity.m_entityRef;
            for (int d = 0; d < 6 && e; ++d) {
                if (ZActor* a = e.QueryInterface<ZActor>()) return a;
                const ZEntityRef p = e.GetLogicalParent();
                e = p ? p : e.GetOwningEntity();
            }
        }
    }
    return PickActorOnRay(s_From, s_Dir);
}

// ---------------------------------------------------------------- per frame

void NpcTagger::BuildSnapshot() {
    std::vector<Marker> s_Markers;
    std::vector<ActorRow> s_Rows;
    SVector3 p {};
    const bool s_HasP = PlayerPos(p);
    const bool s_WantRows = (m_Frame % 15) == 0;

    ZActor* s_Aimed = (m_ShowAimHint || m_ShowWindow) ? PickAimedActor() : nullptr;
    const std::string s_AimedKey = s_Aimed ? KeyOf(s_Aimed) : "";

    std::lock_guard<std::mutex> s_L(m_Mutex);
    if (m_Scene.empty()) { m_Markers.clear(); return; }
    Level& lv = CurrentLevelLocked();

    bool s_HasRepoOnly = false;
    for (const Tag& x : lv.tags) if (x.entityId.empty()) s_HasRepoOnly = true;

    std::vector<std::string> s_HlKeys;
    std::string s_HlNpcs;
    const std::string s_HlLabel = HighlightLabel(m_Highlight);
    ForEachActor([&](ZActor* a) {
        ActorId id;
        if (s_WantRows || s_HasRepoOnly) id = Identify(a);
        else id.key = KeyOf(a);
        Tag* t = nullptr;
        for (Tag& x : lv.tags) if (x.key == id.key) { t = &x; break; }
        // a tag saved with only a repository id (no entity id): adopt this actor's key
        if (!t && s_HasRepoOnly && !id.repoId.empty()) {
            for (Tag& x : lv.tags) if (x.entityId.empty() && x.repoId == id.repoId) { t = &x; x.key = id.key; x.entityId = id.entityId; break; }
        }
        const SVector3 s_Pos = ActorPos(a);
        const float d = s_HasP ? Dist(s_Pos, p) : 0.f;
        const bool s_Alive = a->IsAlive();
        if (s_WantRows) {
            s_Rows.push_back({ id.key, id.name, id.outfit, id.entityId, id.repoId, d, t != nullptr, s_Alive, id.female, id.type, id.charset, id.variation });
        }
        const bool s_Hl = HighlightMatch(a, m_Highlight);
        if (s_Hl) {
            s_HlKeys.push_back(id.key);
            if (s_WantRows) {
                if (!s_HlNpcs.empty()) s_HlNpcs += ",";
                s_HlNpcs += "{\"name\":\"" + Esc(id.name) + "\",\"key\":\"" + Esc(id.key) + "\",\"dist\":" + FmtF(d, 1) +
                            ",\"tagged\":" + (t ? "true" : "false") + ",\"alive\":" + (s_Alive ? "true" : "false") + "}";
            }
        }
        if (t && !TagVisibleLocked(*t)) t = nullptr;   // all its groups are hidden
        if (!t && !s_Hl && id.key != s_AimedKey) return;
        Marker mk;
        if (!ActorBounds(a, mk.transform, mk.bmin, mk.bmax, mk.head)) return;
        mk.dist = d;
        mk.alive = s_Alive;
        mk.aimed = id.key == s_AimedKey;
        mk.highlight = s_Hl;
        if (t) {
            mk.text = t->label.empty() ? t->name : t->label;
            mk.color = TagColorLocked(*t);
            for (size_t i = 0; i < t->groups.size(); ++i) mk.groups += (i ? ", " : "") + t->groups[i];
            t->lastPos = s_Pos;
            t->hasPos = true;
            if (s_Hl) mk.groups = "outfit match" + (mk.groups.empty() ? "" : ", " + mk.groups);
        } else if (s_Hl) {
            mk.text = id.name.empty() ? s_HlLabel : id.name;
            mk.groups = s_HlLabel;
            mk.color = m_Highlight.color;
        } else {
            mk.text = "";   // aimed but untagged: hint only
            mk.color = -1;
        }
        s_Markers.push_back(std::move(mk));
    });

    m_Markers = std::move(s_Markers);
    m_HighlightKeys = std::move(s_HlKeys);
    if (s_WantRows) {
        m_HighlightStatus = "{\n  \"on\": " + std::string(m_Highlight.on ? "true" : "false") + ",\n  \"kit\": \"" + Esc(m_Highlight.kit) +
            "\",\n  \"charset\": " + std::to_string(m_Highlight.charset) + ",\n  \"variation\": " + std::to_string(m_Highlight.variation) +
            ",\n  \"level\": \"" + Esc(lv.display) + "\",\n  \"scene\": \"" + Esc(m_Scene) + "\",\n  \"matched\": " +
            std::to_string(m_HighlightKeys.size()) + ",\n  \"npcs\": [" + s_HlNpcs + "],\n  \"time\": \"" + NowStr() + "\"\n}\n";
        std::sort(s_Rows.begin(), s_Rows.end(), [](const ActorRow& x, const ActorRow& y) { return x.dist < y.dist; });
        m_Rows = std::move(s_Rows);
    }
    m_PlayerPos = p;
    m_HasPlayer = s_HasP;
    m_AimedKey = s_AimedKey;
}

// ---------------------------------------------------------------- highlight by outfit (highlight.json)
// {"on": true, "kit": "Paris_Guard_Security_M_HPA903", "charset": 0, "variation": 2, "label": "...", "color": 4}
// charset / variation -1 (or left out) = any. Re-read within about a second of a change. highlight_status.json
// answers with the level and the matching NPCs.
void NpcTagger::CheckHighlightFile() {
    const fs::path s_File = OutDir() / "highlight.json";
    std::error_code ec;
    if (!fs::exists(s_File, ec)) return;
    const auto s_Time = fs::last_write_time(s_File, ec);
    if (ec) return;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        if (s_Time == m_HighlightTime) return;
        m_HighlightTime = s_Time;
    }
    Highlight s_H;
    try {
        simdjson::dom::parser s_Parser;
        simdjson::dom::element s_Doc = s_Parser.load(s_File.string());
        bool b; int64_t i; std::string_view v;
        s_H.on = s_Doc["on"].get(b) == simdjson::SUCCESS ? b : true;
        if (s_Doc["kit"].get(v) == simdjson::SUCCESS) s_H.kit = Trim(std::string(v));
        if (s_Doc["charset"].get(i) == simdjson::SUCCESS) s_H.charset = static_cast<int>(i);
        if (s_Doc["variation"].get(i) == simdjson::SUCCESS) s_H.variation = static_cast<int>(i);
        if (s_Doc["label"].get(v) == simdjson::SUCCESS) s_H.label = std::string(v);
        if (s_Doc["color"].get(i) == simdjson::SUCCESS) s_H.color = static_cast<int>(((i % c_PaletteSize) + c_PaletteSize) % c_PaletteSize);
    } catch (...) {
        Trace("highlight.json could not be read (JSON error?), highlight unchanged");
        return;
    }
    if (s_H.kit.empty()) s_H.on = false;
    std::lock_guard<std::mutex> s_L(m_Mutex);
    m_Highlight = s_H;
    m_Toast = s_H.on ? "Highlighting " + HighlightLabel(s_H) : "Highlight off";
    m_ToastUntil = Clock::now() + std::chrono::seconds(3);
    Trace(std::string("highlight ") + (s_H.on ? "on: " + HighlightLabel(s_H) : "off"));
}

void NpcTagger::WriteHighlightStatus() {
    std::string s_Text;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        if (m_Scene.empty()) {
            m_HighlightStatus = "{\n  \"on\": " + std::string(m_Highlight.on ? "true" : "false") + ",\n  \"kit\": \"" + Esc(m_Highlight.kit) +
                "\",\n  \"level\": \"\",\n  \"matched\": 0,\n  \"npcs\": [],\n  \"time\": \"" + NowStr() + "\"\n}\n";
        }
        if (m_HighlightStatus.empty() || m_HighlightStatus == m_HighlightStatusWritten) return;
        s_Text = m_HighlightStatus;
        m_HighlightStatusWritten = s_Text;
    }
    WriteFileAtomic(OutDir() / "highlight_status.json", s_Text);
}

// Tag every NPC wearing the highlighted outfit into a group (already tagged ones get the group added). Game thread.
int NpcTagger::TagMatches(const std::string& p_Group) {
    std::vector<ZActor*> s_Hits;
    Highlight s_H;
    { std::lock_guard<std::mutex> s_L(m_Mutex); s_H = m_Highlight; }
    if (!s_H.on) return 0;
    ForEachActor([&](ZActor* a) { if (HighlightMatch(a, s_H)) s_Hits.push_back(a); });
    std::string s_OldActive;
    { std::lock_guard<std::mutex> s_L(m_Mutex); s_OldActive = m_ActiveGroup; m_ActiveGroup = Trim(p_Group); }
    int n = 0;
    for (ZActor* a : s_Hits) {
        if (TagActor(a, "outfit match")) { ++n; continue; }
        if (Trim(p_Group).empty()) continue;
        std::lock_guard<std::mutex> s_L(m_Mutex);
        if (Tag* t = FindTagLocked(KeyOf(a))) {
            std::string s_Csv = Trim(p_Group);
            for (const auto& g : t->groups) s_Csv += "," + g;
            ApplyGroupEditLocked(*t, s_Csv);
            ++n;
        }
    }
    std::lock_guard<std::mutex> s_L(m_Mutex);
    m_ActiveGroup = s_OldActive;
    SaveLocked();
    m_Toast = "Tagged " + std::to_string(n) + " NPC(s) wearing " + HighlightLabel(s_H) + (p_Group.empty() ? "" : " into " + p_Group);
    m_ToastUntil = Clock::now() + std::chrono::seconds(3);
    Trace(m_Toast);
    return n;
}

void NpcTagger::OnFrameUpdate(const SGameUpdateEvent&) {
    ++m_Frame;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        if (m_Scene.empty() && m_LevelPlaying) {
            const std::string s_Scene = CurrentSceneRaw();
            if (!IsMenuScene(s_Scene)) m_Scene = s_Scene;   // plugin enabled mid-level
        }
    }

    // hotkeys (only while the game window has focus)
    DWORD s_Pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &s_Pid);
    const bool s_Focus = s_Pid == GetCurrentProcessId();
    const bool s_TagDown = s_Focus && m_HotkeysEnabled && (GetAsyncKeyState(m_TagKey) & 0x8000) != 0;
    const bool s_LabelDown = s_Focus && m_HotkeysEnabled && (GetAsyncKeyState(m_LabelKey) & 0x8000) != 0;
    if (s_TagDown && !m_WasTagKeyDown) {
        try {
            ZActor* a = PickAimedActor();
            if (a) ToggleTag(a, "hotkey");
            else {
                std::lock_guard<std::mutex> s_L(m_Mutex);
                m_Toast = "No NPC in the crosshair";
                m_ToastUntil = Clock::now() + std::chrono::milliseconds(1500);
            }
        } catch (...) { Trace("exception on tag hotkey"); }
    }
    if (s_LabelDown && !m_WasLabelKeyDown) {
        m_ShowLabels = !m_ShowLabels;
        SetSettingBool("npctagger", "show_labels", m_ShowLabels);
    }
    m_WasTagKeyDown = s_TagDown;
    m_WasLabelKeyDown = s_LabelDown;

    // requests from the window
    std::vector<std::string> s_Toggle, s_Untag;
    bool s_Click = false;
    SVector3 s_From, s_Dir;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Toggle.swap(m_PendingToggleKeys);
        s_Untag.swap(m_PendingUntagKeys);
        s_Click = m_PendingClick;
        s_From = m_ClickFrom;
        s_Dir = m_ClickDir;
        m_PendingClick = false;
    }
    try {
        for (const auto& k : s_Toggle) {
            if (ZActor* a = FindActorByKey(k)) ToggleTag(a, "window");
        }
        for (const auto& k : s_Untag) UntagKey(k, "window");
        if (s_Click) {
            ZActor* a = nullptr;
            if (Globals::CollisionManager && *Globals::CollisionManager) {
                ZRayQueryInput s_In {
                    .m_vFrom = float4(s_From.x, s_From.y, s_From.z, 1.f),
                    .m_vTo = float4(s_From.x + s_Dir.x * 120.f, s_From.y + s_Dir.y * 120.f, s_From.z + s_Dir.z * 120.f, 1.f),
                };
                ZRayQueryOutput s_Out {};
                if ((*Globals::CollisionManager)->RayCastClosestHit(s_In, &s_Out) && s_Out.m_pBlockingSpatialEntity.m_pInterfaceRef) {
                    ZEntityRef e = s_Out.m_pBlockingSpatialEntity.m_entityRef;
                    for (int d = 0; d < 6 && e && !a; ++d) {
                        a = e.QueryInterface<ZActor>();
                        const ZEntityRef p = e.GetLogicalParent();
                        e = p ? p : e.GetOwningEntity();
                    }
                }
            }
            if (!a) a = PickActorOnRay(s_From, s_Dir);
            if (a) ToggleTag(a, "click");
        }
    } catch (...) { Trace("exception handling window requests"); }

    std::string s_TagGroup;
    bool s_TagMatches = false;
    { std::lock_guard<std::mutex> s_L(m_Mutex); s_TagMatches = m_PendingTagMatches; s_TagGroup = m_PendingTagMatchesGroup; m_PendingTagMatches = false; }
    if (s_TagMatches) { try { TagMatches(s_TagGroup); } catch (...) { Trace("exception in TagMatches"); } }

    try { BuildSnapshot(); } catch (...) { Trace("exception in BuildSnapshot"); }
}

void NpcTagger::OnAlwaysUpdate(const SGameUpdateEvent&) {
    static int s_N = 0;
    if (++s_N % 30 == 0) {
        try { RunCommands(); } catch (...) { Trace("exception in RunCommands"); }
    }
    if (s_N % 60 == 15) {
        try { CheckFileChanged(); } catch (...) { Trace("exception in CheckFileChanged"); }
    }
    if (s_N % 30 == 20) {
        try { CheckHighlightFile(); WriteHighlightStatus(); } catch (...) { Trace("exception in highlight"); }
    }
    try { AutoTick(); } catch (...) { Trace("exception in AutoTick"); m_AutoState = AutoState::Done; }
}

// ---------------------------------------------------------------- part probe (r5): an NPC's entity tree and its body parts
// partdump <target>   writes partdump-<time>.json: every entity under the actor (and its character entity) by blueprint
//                     sub-entities, with names, entity ids, property names and m_pMeshResource where present.
// parthide <target> <mesh hex> [visible|mesh|enabled]   tries to hide the parts showing that mesh, one way.

struct ProbeNode {
    int depth = 0;
    std::string root, name, props;
    uint64_t id = 0, mesh = 0;
    ZEntityType** obj = nullptr;
    ZEntityRef ref;
};

// SEH-guarded reads (r5b): the probe walks engine structures it does not know, and the first version took the game
// down. Every raw read goes through one of these; a bad pointer only skips that entity. No C++ objects inside __try.
static bool SehCount(ZEntityBlueprintFactoryBase* f, int64_t* p_Out) {
    __try { *p_Out = f->GetSubEntitiesCount(); return *p_Out >= 0 && *p_Out < 100000; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SehSub(ZEntityBlueprintFactoryBase* f, ZEntityType** p_Root, int i, ZEntityType*** p_Out, ZEntityBlueprintFactoryBase** p_OutF) {
    __try { *p_Out = f->GetSubEntity(p_Root, i); *p_OutF = f->GetSubEntityBlueprint(i); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SehIsTemplate(ZEntityBlueprintFactoryBase* f, bool* p_Out) {
    __try { *p_Out = f && f->IsTemplateEntityBlueprintFactory(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SehTemplateName(ZEntityBlueprintFactoryBase* f, int i, char* p_Buf, size_t p_Len) {
    __try {
        auto* t = reinterpret_cast<ZTemplateEntityBlueprintFactory*>(f);
        if (!t->m_pTemplateEntityBlueprint || i >= static_cast<int>(t->m_pTemplateEntityBlueprint->subEntities.size())) return false;
        const char* s = t->m_pTemplateEntityBlueprint->subEntities[i].entityName.c_str();
        size_t k = 0;
        for (; s && s[k] && k + 1 < p_Len; ++k) p_Buf[k] = s[k];
        p_Buf[k] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SehEntityId(ZEntityType** e, uint64_t* p_Out) {
    __try {
        if (!e || !*e) return false;
        ZEntityRef r(e);
        auto* s_E = r.GetEntity();
        if (!s_E || !s_E->GetType()) return false;
        *p_Out = s_E->GetType()->m_nEntityID;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
static bool SehBlueprint(ZEntityType** e, ZEntityBlueprintFactoryBase** p_Out) {
    __try { ZEntityRef r(e); *p_Out = r.GetBlueprintFactory(); return true; } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// property names (space separated, cut at p_Len) and the m_pMeshResource value read raw from the entity
static bool SehProps(ZEntityType** e, char* p_Buf, size_t p_Len, uint64_t* p_Mesh) {
    __try {
        *p_Mesh = 0;
        p_Buf[0] = 0;
        ZEntityRef r(e);
        auto* s_E = r.GetEntity();
        if (!s_E || !s_E->GetType() || !s_E->GetType()->m_pPropertyData) return true;
        size_t k = 0;
        const uint32_t n = s_E->GetType()->m_pPropertyData->size();
        for (uint32_t i = 0; i < n && i < 80; ++i) {
            const SPropertyData* p = &(*s_E->GetType()->m_pPropertyData)[i];
            const auto* s_Info = p->GetPropertyInfo();
            if (!s_Info || !s_Info->m_pszPropertyName) continue;
            const char* s = s_Info->m_pszPropertyName;
            if (k && k + 1 < p_Len) p_Buf[k++] = ' ';
            for (size_t j = 0; s[j] && k + 1 < p_Len; ++j) p_Buf[k++] = s[j];
            if (strcmp(s, "m_pMeshResource") == 0) {
                const uintptr_t a = reinterpret_cast<uintptr_t>(e) + p->m_nPropertyOffset;
                const uint32_t hi = *reinterpret_cast<const uint32_t*>(a), lo = *reinterpret_cast<const uint32_t*>(a + 4);
                *p_Mesh = (static_cast<uint64_t>(hi) << 32) | lo;
                if (*p_Mesh == 0xFFFFFFFFFFFFFFFFull) *p_Mesh = 0;
            }
        }
        p_Buf[k] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static uint32_t PropIdOf(const ZEntityRef& e, const char* p_Name) {
    auto* s_E = e.GetEntity();
    if (!s_E || !s_E->GetType() || !s_E->GetType()->m_pPropertyData) return 0;
    for (uint32_t i = 0; i < s_E->GetType()->m_pPropertyData->size(); ++i) {
        const SPropertyData* p = &(*s_E->GetType()->m_pPropertyData)[i];
        const auto* s_Info = p->GetPropertyInfo();
        if (s_Info && s_Info->m_pszPropertyName && strcmp(s_Info->m_pszPropertyName, p_Name) == 0) return p->m_nPropertyID;
    }
    return 0;
}

static void ProbeAdd(ZEntityType** e, const std::string& p_Root, const std::string& p_Name, int p_Depth, std::vector<ProbeNode>& p_Out) {
    ProbeNode s_Node;
    s_Node.depth = p_Depth;
    s_Node.root = p_Root;
    s_Node.name = p_Name;
    s_Node.obj = e;
    s_Node.ref = ZEntityRef(e);
    if (!SehEntityId(e, &s_Node.id)) return;
    static char s_Buf[2048];
    if (SehProps(e, s_Buf, sizeof(s_Buf), &s_Node.mesh)) s_Node.props = s_Buf;
    p_Out.push_back(s_Node);
}

// Template factories only: their sub-entity slots are what the Editor's entity tree walks (instance root + index).
static void ProbeWalk(ZEntityBlueprintFactoryBase* p_Factory, ZEntityType** p_Root, const std::string& p_RootName, int p_Depth,
                      std::vector<ProbeNode>& p_Out) {
    bool s_Tpl = false;
    if (!p_Factory || !p_Root || p_Depth > 6 || p_Out.size() > 600 || !SehIsTemplate(p_Factory, &s_Tpl) || !s_Tpl) return;
    int64_t n = 0;
    if (!SehCount(p_Factory, &n)) return;
    for (int i = 0; i < n && p_Out.size() <= 600; ++i) {
        ZEntityType** s_Sub = nullptr;
        ZEntityBlueprintFactoryBase* s_SubF = nullptr;
        if (!SehSub(p_Factory, p_Root, i, &s_Sub, &s_SubF) || !s_Sub) continue;
        char s_Name[200] = {};
        SehTemplateName(p_Factory, i, s_Name, sizeof(s_Name));
        const size_t s_Before = p_Out.size();
        ProbeAdd(s_Sub, p_RootName, s_Name, p_Depth, p_Out);
        if (p_Out.size() == s_Before) continue;
        if (s_SubF && s_SubF != p_Factory && s_Sub != p_Root) ProbeWalk(s_SubF, s_Sub, p_RootName, p_Depth + 1, p_Out);
    }
}

// The base character's geometry root (ZHM5BaseCharacter::m_pGeomLinkedEntityInterface), found through the actor or
// its character entity; r5c: the character entity alone has no sub-entities.
static bool SehGeom(ZEntityType** e, ZEntityType*** p_Out, ZEntityType*** p_Owner) {
    __try {
        ZEntityRef r(e);
        auto* c = r.QueryInterface<ZHM5BaseCharacter>();
        if (!c) return false;
        *p_Out = c->m_pGeomLinkedEntityInterface.m_entityRef.m_pObj;
        ZEntityRef g(*p_Out);
        *p_Owner = *p_Out ? g.GetOwningEntity().m_pObj : nullptr;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void ProbeRoot(ZEntityType** e, const std::string& p_Name, std::vector<ProbeNode>& p_Out) {
    if (!e) return;
    for (const ProbeNode& n : p_Out) if (n.obj == e) return;   // already walked
    ProbeAdd(e, p_Name, "(" + p_Name + ")", 0, p_Out);
    ZEntityBlueprintFactoryBase* s_F = nullptr;
    if (SehBlueprint(e, &s_F)) ProbeWalk(s_F, e, p_Name, 1, p_Out);
}

static std::vector<ProbeNode> ProbeActor(ZActor* a) {
    std::vector<ProbeNode> s_Out;
    ZEntityType** s_Actor = ActorRef(a).m_pObj;
    ZEntityType** s_Char = a->m_rCharacter.m_entityRef.m_pObj;
    ProbeRoot(s_Char, "character", s_Out);
    for (ZEntityType** s_From : { s_Actor, s_Char }) {
        ZEntityType** s_Geom = nullptr;
        ZEntityType** s_Owner = nullptr;
        if (s_From && SehGeom(s_From, &s_Geom, &s_Owner)) {
            ProbeRoot(s_Geom, s_From == s_Actor ? "geom (via actor)" : "geom (via character)", s_Out);
            ProbeRoot(s_Owner, "geom owner", s_Out);
        }
    }
    return s_Out;
}

// ---------------------------------------------------------------- commands.txt (runner plugin_cmd, datadir NpcTagger)
//   ping | info | list [radius] | tags | tag <name|#entityid|nearest|aimed> | untag <name|#entityid|all>
//   highlight <kit> [charset] [variation] | highlight off | tagmatches [group]

void NpcTagger::RunCommands() {
    const fs::path s_Cmd = OutDir() / "commands.txt";
    std::error_code ec;
    if (!fs::exists(s_Cmd, ec)) return;
    std::vector<std::string> s_Lines;
    {
        std::ifstream f(s_Cmd);
        std::string l;
        while (std::getline(f, l)) if (!Trim(l).empty()) s_Lines.push_back(Trim(l));
    }
    fs::remove(s_Cmd, ec);
    for (const auto& l : s_Lines) {
        try { RunCommand(l); } catch (...) { Result(l, false, "exception"); }
    }
}

static std::string RowJson(const NpcTagger::ActorRow& r) {
    return "{\"name\":\"" + Esc(r.name) + "\",\"key\":\"" + Esc(r.key) + "\",\"outfit\":\"" + Esc(r.outfit) +
           "\",\"repo_id\":\"" + Esc(r.repoId) + "\",\"dist\":" + FmtF(r.dist, 1) + ",\"tagged\":" +
           (r.tagged ? "true" : "false") + ",\"alive\":" + (r.alive ? "true" : "false") +
           ",\"charset\":" + std::to_string(r.charset) + ",\"variation\":" + std::to_string(r.variation) + "}";
}

void NpcTagger::RunCommand(const std::string& p_Line) {
    std::stringstream ss(p_Line);
    std::string s_Verb;
    ss >> s_Verb;
    s_Verb = Lower(s_Verb);
    std::string s_Rest;
    std::getline(ss, s_Rest);
    s_Rest = Trim(s_Rest);

    std::string s_Scene, s_Display;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Scene = m_Scene;
        s_Display = s_Scene.empty() ? "" : LevelDisplayName(s_Scene);
    }

    if (s_Verb == "ping") {
        Result(p_Line, true, "pong; session " + m_SessionStamp + "; level " + (s_Display.empty() ? "(none)" : s_Display));
        return;
    }
    if (s_Verb == "info" || s_Verb == "tags") {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        std::string d = "[";
        int n = 0;
        if (!m_Scene.empty()) {
            for (const Tag& t : CurrentLevelLocked().tags) { if (n++) d += ","; d += TagJson(t, ""); }
        }
        size_t s_All = 0;
        for (const auto& [k, lv] : m_Levels) s_All += lv.tags.size();
        Result(p_Line, true, std::to_string(n) + " tag(s) in " + (s_Display.empty() ? "(no level)" : s_Display) + ", " +
               std::to_string(s_All) + " in all levels; markers drawn: " + std::to_string(m_Markers.size()), d + "]");
        return;
    }
    if (s_Verb == "highlight") {
        Highlight s_H;
        std::stringstream hs(s_Rest);
        std::string s_Kit;
        hs >> s_Kit;
        if (!s_Kit.empty() && Lower(s_Kit) != "off") {
            s_H.on = true;
            s_H.kit = s_Kit;
            if (!(hs >> s_H.charset)) s_H.charset = -1;
            if (!(hs >> s_H.variation)) s_H.variation = -1;
        }
        std::lock_guard<std::mutex> s_L(m_Mutex);
        m_Highlight = s_H;
        Result(p_Line, true, s_H.on ? "highlighting " + HighlightLabel(s_H) : "highlight off");
        return;
    }
    if (s_Scene.empty()) { Result(p_Line, false, "no level loaded"); return; }

    if (s_Verb == "tagmatches") {
        const int n = TagMatches(s_Rest);
        Result(p_Line, true, "tagged " + std::to_string(n) + " NPC(s) wearing the highlighted outfit");
        return;
    }
    if (s_Verb == "list") {
        float r = 1e9f;
        if (!s_Rest.empty()) { try { r = std::stof(s_Rest); } catch (...) {} }
        std::lock_guard<std::mutex> s_L(m_Mutex);
        std::string d = "[";
        int n = 0;
        for (const auto& row : m_Rows) { if (row.dist > r) continue; if (n++) d += ","; d += RowJson(row); }
        Result(p_Line, true, std::to_string(n) + " NPC(s) within range; " + std::to_string(m_Rows.size()) + " active in total" +
               (m_Rows.empty() ? std::string() : ", nearest " + m_Rows.front().name + " at " + FmtF(m_Rows.front().dist, 1) + " m") +
               (m_HasPlayer ? "" : " (no player position)"), d + "]");
        return;
    }

    if (s_Verb == "partdump" || s_Verb == "parthide") {
        std::stringstream ps(s_Rest);
        std::string s_Target, s_MeshHex, s_How;
        ps >> s_Target >> s_MeshHex >> s_How;
        const std::string w = Lower(s_Target);
        ZActor* s_Hit = nullptr;
        if (w == "aimed") s_Hit = PickAimedActor();
        else if (w == "nearest" || w.empty()) {
            SVector3 p;
            float s_Best = 1e9f;
            if (PlayerPos(p)) ForEachActor([&](ZActor* a) { const float d = Dist(ActorPos(a), p); if (d < s_Best) { s_Best = d; s_Hit = a; } });
        }
        else ForEachActor([&](ZActor* a) { if (!s_Hit) { const ActorId id = Identify(a); if ((w[0] == '#' && id.entityId == w.substr(1)) || Lower(id.name) == w) s_Hit = a; } });
        if (!s_Hit) { Result(p_Line, false, "no such NPC"); return; }
        const ActorId id = Identify(s_Hit);
        const std::vector<ProbeNode> s_Nodes = ProbeActor(s_Hit);
        if (s_Verb == "partdump") {
            std::string j = "{\n  \"name\": \"" + Esc(id.name) + "\",\n  \"key\": \"" + Esc(id.key) + "\",\n  \"outfit\": \"" + Esc(id.outfit) +
                "\",\n  \"charset\": " + std::to_string(id.charset) + ",\n  \"variation\": " + std::to_string(id.variation) + ",\n  \"nodes\": [\n";
            int s_Meshes = 0;
            for (size_t i = 0; i < s_Nodes.size(); ++i) {
                const ProbeNode& n = s_Nodes[i];
                if (n.mesh) ++s_Meshes;
                j += "    {\"root\":\"" + Esc(n.root) + "\",\"depth\":" + std::to_string(n.depth) + ",\"name\":\"" + Esc(n.name) + "\",\"id\":\"" +
                     Hex16(n.id) + "\",\"mesh\":\"" + (n.mesh ? Hex16(n.mesh) : "") + "\",\"props\":\"" + Esc(n.props) + "\"}" +
                     (i + 1 < s_Nodes.size() ? ",\n" : "\n");
            }
            j += "  ]\n}\n";
            const std::string s_File = "partdump-" + NowStr("%Y%m%d-%H%M%S") + ".json";
            WriteFileAtomic(OutDir() / s_File, j);
            Result(p_Line, true, std::to_string(s_Nodes.size()) + " entities, " + std::to_string(s_Meshes) + " with a mesh, under " + id.name +
                   " (" + id.outfit + " cs" + std::to_string(id.charset) + " v" + std::to_string(id.variation) + ") -> " + s_File);
            return;
        }
        uint64_t s_Mesh = 0;
        try { s_Mesh = std::stoull(s_MeshHex, nullptr, 16); } catch (...) {}
        if (!s_Mesh) { Result(p_Line, false, "parthide <target> <mesh hex> [visible|mesh|enabled]"); return; }
        std::string s_Done;
        int s_Found = 0;
        for (const ProbeNode& n : s_Nodes) {
            if (n.mesh != s_Mesh) continue;
            ++s_Found;
            bool ok = false;
            std::string s_Way;
            try {
                ZEntityRef r = n.ref;
                if ((s_How.empty() || s_How == "visible") && PropIdOf(r, "m_bVisible")) { ok = r.SetProperty<bool>(PropIdOf(r, "m_bVisible"), false); s_Way = "m_bVisible=false"; }
                else if ((s_How.empty() || s_How == "enabled") && PropIdOf(r, "m_bEnabled")) { ok = r.SetProperty<bool>(PropIdOf(r, "m_bEnabled"), false); s_Way = "m_bEnabled=false"; }
                else if (s_How.empty() || s_How == "mesh") { ok = r.SetProperty<ZRuntimeResourceID>(PropIdOf(r, "m_pMeshResource"), ZRuntimeResourceID()); s_Way = "m_pMeshResource=none"; }
            } catch (...) { s_Way += " (exception)"; }
            s_Done += (s_Done.empty() ? "" : "; ") + n.name + " " + Hex16(n.id) + ": " + s_Way + (ok ? " ok" : " failed");
        }
        Result(p_Line, s_Found > 0, s_Found ? s_Done : "no part with mesh " + s_MeshHex + " under " + id.name);
        return;
    }
    if (s_Verb == "tag" || s_Verb == "untag") {
        const std::string w = Lower(s_Rest);
        if (s_Verb == "untag" && w == "all") {
            std::vector<std::string> s_Keys;
            {
                std::lock_guard<std::mutex> s_L(m_Mutex);
                for (const Tag& t : CurrentLevelLocked().tags) s_Keys.push_back(t.key);
            }
            for (const auto& k : s_Keys) UntagKey(k, "command");
            Result(p_Line, true, "untagged " + std::to_string(s_Keys.size()));
            return;
        }
        ZActor* s_Hit = nullptr;
        if (w == "aimed") s_Hit = PickAimedActor();
        else if (w == "nearest") {
            SVector3 p;
            float s_Best = 1e9f;
            if (PlayerPos(p)) ForEachActor([&](ZActor* a) { const float d = Dist(ActorPos(a), p); if (d < s_Best) { s_Best = d; s_Hit = a; } });
        }
        else {
            ForEachActor([&](ZActor* a) {
                if (s_Hit) return;
                const ActorId id = Identify(a);
                if ((!w.empty() && w[0] == '#' && id.entityId == w.substr(1)) || Lower(id.name) == w) s_Hit = a;
            });
        }
        if (!s_Hit) { Result(p_Line, false, "no such NPC"); return; }
        const ActorId id = Identify(s_Hit);
        const bool ok = s_Verb == "tag" ? TagActor(s_Hit, "command") : UntagKey(id.key, "command");
        Result(p_Line, ok, (ok ? std::string(s_Verb == "tag" ? "tagged " : "untagged ") : std::string("unchanged ")) + id.name + " " + id.key);
        return;
    }
    Result(p_Line, false, "unknown command (ping info tags list tag untag highlight tagmatches partdump parthide)");
}

// ---------------------------------------------------------------- autotest (runner "autotest" with datadir NpcTagger)
// autotest.txt: scene keys|none, settle <s>, menuwait <s>, timeout <s>, actors near <radius> <count>, tag clear
// In the level: tags the <count> nearest NPCs (keeps tags already saved), saves, re-reads tags.json and checks them.

void NpcTagger::LoadAutoCfg() {
    const fs::path s_F = OutDir() / "autotest.txt";
    std::error_code ec;
    if (!fs::exists(s_F, ec)) return;
    std::ifstream f(s_F);
    std::string l;
    while (std::getline(f, l)) {
        l = Trim(l);
        if (l.empty() || l[0] == '#') continue;
        const auto sp = l.find(' ');
        const std::string k = Lower(l.substr(0, sp)), v = sp == std::string::npos ? "" : Trim(l.substr(sp + 1));
        try {
            if (k == "scene") m_AutoScene = Lower(v);
            else if (k == "settle") m_AutoSettle = std::stod(v);
            else if (k == "menuwait") m_AutoMenuWait = std::stod(v);
            else if (k == "timeout") m_AutoLoadTimeout = std::max(60.0, std::stod(v));
            else if (k == "actors") {
                std::stringstream as(Lower(v));
                std::string s_Mode;
                as >> s_Mode;
                if (s_Mode == "near") as >> m_AutoRadius >> m_AutoCount;
            }
            else if (k == "tag") m_AutoClear = Lower(v) == "clear";
        } catch (...) { Trace("autotest.txt: bad value in: " + l); }
    }
    f.close();
    fs::rename(s_F, OutDir() / "autotest.used.txt", ec);
    if (ec) fs::remove(s_F, ec);
    fs::remove(OutDir() / "autotest_done.json", ec);
    fs::remove(OutDir() / "autotest_state.txt", ec);
    m_AutoState = AutoState::WaitMenu;
    m_AutoT0 = Clock::now();
    Trace("autotest armed: scene=" + m_AutoScene + " near " + FmtF(m_AutoRadius, 0) + " m x" + std::to_string(m_AutoCount));
}

void NpcTagger::WriteAutoDone(const std::string& p_Status, const std::string& p_Msg) {
    std::string s_Scene;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Scene = m_Scene;
    }
    const std::string j = "{\"status\":\"" + Esc(p_Status) + "\",\"msg\":\"" + Esc(p_Msg) + "\",\"time\":\"" + NowStr() +
                          "\",\"run_dir\":\"\",\"shots_ok\":0,\"shots_failed\":0,\"scene\":\"" + Esc(s_Scene) + "\"}";
    std::lock_guard<std::mutex> s_L(g_FileMutex);
    std::ofstream(OutDir() / "autotest_done.json") << j << "\n";
}

void NpcTagger::AutoTick() {
    if (m_AutoState == AutoState::Off) return;
    static int s_Last = -1;
    if (static_cast<int>(m_AutoState) != s_Last) {
        s_Last = static_cast<int>(m_AutoState);
        static const char* c_Names[] = { "off", "waitmenu", "waitlevel", "settle", "done" };
        std::lock_guard<std::mutex> s_L(g_FileMutex);
        std::ofstream(OutDir() / "autotest_state.txt") << c_Names[s_Last] << " " << NowStr() << "\n";
    }
    if (m_AutoState == AutoState::Done) return;

    const std::string s_Scene = CurrentSceneRaw();
    bool s_Playing;
    {
        std::lock_guard<std::mutex> s_L(m_Mutex);
        s_Playing = m_LevelPlaying;
    }
    const bool s_InLevel = s_Playing && !IsMenuScene(s_Scene);

    switch (m_AutoState) {
    case AutoState::WaitMenu: {
        if (s_InLevel) { m_AutoState = AutoState::Settle; m_AutoT0 = Clock::now(); break; }
        if (m_AutoScene == "none") { m_AutoState = AutoState::WaitLevel; m_AutoT0 = Clock::now(); break; }
        ZEntitySceneContext* c = Globals::Hitman5Module ? Globals::Hitman5Module->m_pEntitySceneContext : nullptr;
        const bool s_Menu = s_Scene.find("frontend") != std::string::npos && c &&
                            static_cast<int>(c->m_LoadingStage) >= static_cast<int>(ESceneLoadingStage::eLoading_SceneActivated);
        static Clock::time_point s_MenuSince {};
        if (!s_Menu) s_MenuSince = {};
        else if (s_MenuSince == Clock::time_point {}) { s_MenuSince = Clock::now(); Trace("autotest: main menu is up"); }
        else if (Since(s_MenuSince) >= m_AutoMenuWait) {
            // the runner drives the menus with key presses (scene keys); we wait for the level
            {
                std::lock_guard<std::mutex> s_L(g_FileMutex);
                std::ofstream(OutDir() / "autotest_state.txt") << "menuready " << NowStr() << "\n";
            }
            m_AutoState = AutoState::WaitLevel;
            m_AutoT0 = Clock::now();
        }
        if (m_AutoState == AutoState::WaitMenu && Since(m_AutoT0) > 600.0) {
            WriteAutoDone("timeout", "main menu never came up (scene=" + s_Scene + ")");
            m_AutoState = AutoState::Done;
        }
        break;
    }
    case AutoState::WaitLevel:
        if (s_InLevel) { m_AutoState = AutoState::Settle; m_AutoT0 = Clock::now(); Trace("autotest: level playing: " + s_Scene); }
        else if (Since(m_AutoT0) > m_AutoLoadTimeout) {
            WriteAutoDone("timeout", "level did not reach Playing in " + std::to_string(static_cast<int>(m_AutoLoadTimeout)) + " s");
            m_AutoState = AutoState::Done;
        }
        break;
    case AutoState::Settle: {
        if (!s_InLevel) { m_AutoState = AutoState::WaitLevel; m_AutoT0 = Clock::now(); break; }
        if (Since(m_AutoT0) < m_AutoSettle || !SDK()->GetLocalPlayer()) break;

        size_t s_Before = 0;
        std::vector<std::string> s_Existing;
        {
            std::lock_guard<std::mutex> s_L(m_Mutex);
            if (m_Scene.empty()) m_Scene = s_Scene;
            for (const Tag& t : CurrentLevelLocked().tags) s_Existing.push_back(t.key);
            s_Before = s_Existing.size();
        }
        if (m_AutoClear) { for (const auto& k : s_Existing) UntagKey(k, "autotest clear"); s_Existing.clear(); }

        // how many saved tags are present in the level right now (persistence check across runs)
        int s_Present = 0;
        for (const auto& k : s_Existing) if (FindActorByKey(k)) ++s_Present;

        SVector3 p;
        std::vector<std::pair<float, ZActor*>> s_Near;
        int s_Total = 0;
        float s_Nearest = -1.f;
        const bool s_HasPlayerPos = PlayerPos(p);
        ForEachActor([&](ZActor* a) {
            ++s_Total;
            if (!s_HasPlayerPos) return;
            const float d = Dist(ActorPos(a), p);
            if (s_Nearest < 0.f || d < s_Nearest) s_Nearest = d;
            if (d <= m_AutoRadius) s_Near.push_back({ d, a });
        });
        std::sort(s_Near.begin(), s_Near.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
        int s_New = 0;
        std::string s_Names;
        for (const auto& [d, a] : s_Near) {
            if (s_New >= m_AutoCount) break;
            if (TagActor(a, "autotest")) { ++s_New; s_Names += (s_Names.empty() ? "" : ", ") + Identify(a).name + " (" + FmtF(d, 1) + " m)"; }
        }
        m_ShowLabels = true;

        // re-read the file and count this level's tags
        int s_InFile = -1;
        std::error_code s_Ec;
        if (!fs::exists(OutDir() / "tags.json", s_Ec)) s_InFile = 0;
        else try {
            simdjson::dom::parser s_Parser;
            simdjson::dom::element s_Doc = s_Parser.load((OutDir() / "tags.json").string());
            s_InFile = 0;
            for (simdjson::dom::element s_Lv : s_Doc["levels"].get_array()) {
                if (std::string(std::string_view(s_Lv["scene"].get_string())) == s_Scene) s_InFile = static_cast<int>(s_Lv["npcs"].get_array().size());
            }
        } catch (...) { s_InFile = -1; }
        size_t s_Now = 0;
        {
            std::lock_guard<std::mutex> s_L(m_Mutex);
            s_Now = CurrentLevelLocked().tags.size();
        }
        const bool ok = s_InFile == static_cast<int>(s_Now) && (s_New > 0 || s_Near.empty() || s_Existing.size() >= s_Near.size());
        WriteAutoDone(ok ? "ok" : "partial",
                      "level " + LevelDisplayName(s_Scene) + ": " + std::to_string(s_Before) + " saved tag(s) before (" +
                      std::to_string(s_Present) + " present), tagged " + std::to_string(s_New) + " new [" + s_Names + "], now " +
                      std::to_string(s_Now) + ", tags.json has " + std::to_string(s_InFile) + " for this level; " +
                      std::to_string(s_Near.size()) + " NPC(s) within " + FmtF(m_AutoRadius, 0) + " m, " + std::to_string(s_Total) +
                      " active in total, nearest at " + FmtF(s_Nearest, 1) + " m" + (s_HasPlayerPos ? "" : " (no player position)"));
        m_AutoState = AutoState::Done;
        break;
    }
    default:
        break;
    }
}

// ---------------------------------------------------------------- UI (render thread)

void NpcTagger::OnDrawMenu() {
    if (ImGui::Button("NPC TAGGER")) {
        m_ShowWindow = !m_ShowWindow;
    }
}

void NpcTagger::OnDraw3D(IRenderer* p_Renderer) {
    if (!m_ShowLabels || !m_ShowBoxes) return;
    std::lock_guard<std::mutex> s_L(m_Mutex);
    for (const Marker& mk : m_Markers) {
        if (mk.color < 0 || mk.dist > m_MaxLabelDistance) continue;
        p_Renderer->DrawOBB3D(mk.bmin, mk.bmax, mk.transform, PaletteVec(mk.color, mk.alive ? 1.f : 0.5f));
    }
}

void NpcTagger::OnDrawUI(bool p_HasFocus) {
    // click-to-tag: left click in the world while the SDK overlay is open
    if (p_HasFocus && m_ClickToTag && !ImGui::GetIO().WantCaptureMouse && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const ImVec2 s_M = ImGui::GetIO().MousePos;
        SVector3 s_From, s_Dir;
        if (SDK()->ScreenToWorld(SVector2(s_M.x, s_M.y), s_From, s_Dir)) {
            std::lock_guard<std::mutex> s_L(m_Mutex);
            m_PendingClick = true;
            m_ClickFrom = s_From;
            m_ClickDir = s_Dir;
        }
    }

    DrawLabels();
    if (m_ShowWindow && p_HasFocus) DrawWindow();
}

void NpcTagger::DrawLabels() {
    ImDrawList* s_Dl = ImGui::GetBackgroundDrawList();
    const ImVec2 s_Disp = ImGui::GetIO().DisplaySize;
    std::lock_guard<std::mutex> s_L(m_Mutex);

    if (m_ShowLabels) {
        ImFont* s_Font = SDK()->GetImGuiBoldFont();
        const float s_Size = 18.f;
        for (const Marker& mk : m_Markers) {
            if (mk.dist > m_MaxLabelDistance) continue;
            SVector2 s;
            if (!SDK()->WorldToScreen(mk.head, s)) continue;
            if (s.x < -50 || s.y < -50 || s.x > s_Disp.x + 50 || s.y > s_Disp.y + 50) continue;
            if (mk.color < 0) {
                // aimed, untagged: small hint
                if (!m_ShowAimHint) continue;
                const char* s_Hint = "F9: tag";
                const ImVec2 ts = s_Font ? s_Font->CalcTextSizeA(14.f, FLT_MAX, 0.f, s_Hint) : ImGui::CalcTextSize(s_Hint);
                const ImVec2 a(s.x - ts.x * 0.5f - 5, s.y - ts.y - 6), b(s.x + ts.x * 0.5f + 5, s.y);
                s_Dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 130), 4.f);
                s_Dl->AddText(s_Font, 14.f, ImVec2(a.x + 5, a.y + 3), IM_COL32(255, 255, 255, 200), s_Hint);
                continue;
            }
            std::string s_Text = mk.text;
            if (!mk.alive) s_Text += "  (down)";
            std::string s_Sub = mk.groups;
            if (m_ShowDistance) s_Sub += (s_Sub.empty() ? "" : "  |  ") + FmtF(mk.dist, 0) + " m";
            if (mk.aimed) s_Sub += s_Sub.empty() ? "F9: untag" : "  |  F9: untag";
            const ImVec2 ts = s_Font ? s_Font->CalcTextSizeA(s_Size, FLT_MAX, 0.f, s_Text.c_str()) : ImGui::CalcTextSize(s_Text.c_str());
            const ImVec2 ss = s_Sub.empty() ? ImVec2(0, 0) : (s_Font ? s_Font->CalcTextSizeA(13.f, FLT_MAX, 0.f, s_Sub.c_str()) : ImGui::CalcTextSize(s_Sub.c_str()));
            const float w = std::max(ts.x, ss.x) + 16.f;
            const float h = ts.y + (s_Sub.empty() ? 0.f : ss.y + 2.f) + 8.f;
            const ImVec2 a(s.x - w * 0.5f, s.y - h - 10.f), b(s.x + w * 0.5f, s.y - 10.f);
            const ImU32 s_Col = PaletteCol(mk.color, mk.alive ? 255 : 140);
            s_Dl->AddRectFilled(a, b, IM_COL32(10, 10, 14, 185), 5.f);
            s_Dl->AddRect(a, b, s_Col, 5.f, 0, 2.f);
            s_Dl->AddRectFilled(ImVec2(a.x, a.y), ImVec2(a.x + 5.f, b.y), s_Col, 5.f, ImDrawFlags_RoundCornersLeft);
            s_Dl->AddText(s_Font, s_Size, ImVec2(a.x + 10.f, a.y + 4.f), IM_COL32(255, 255, 255, mk.alive ? 255 : 170), s_Text.c_str());
            if (!s_Sub.empty()) s_Dl->AddText(s_Font, 13.f, ImVec2(a.x + 10.f, a.y + 6.f + ts.y), IM_COL32(210, 210, 210, 220), s_Sub.c_str());
            // pointer triangle down to the head
            s_Dl->AddTriangleFilled(ImVec2(s.x - 6.f, b.y), ImVec2(s.x + 6.f, b.y), ImVec2(s.x, b.y + 8.f), s_Col);
        }
    }

    if (!m_Toast.empty() && Clock::now() < m_ToastUntil) {
        ImFont* s_Font = SDK()->GetImGuiBoldFont();
        const ImVec2 ts = s_Font ? s_Font->CalcTextSizeA(20.f, FLT_MAX, 0.f, m_Toast.c_str()) : ImGui::CalcTextSize(m_Toast.c_str());
        const ImVec2 a(s_Disp.x * 0.5f - ts.x * 0.5f - 12.f, s_Disp.y * 0.72f), b(s_Disp.x * 0.5f + ts.x * 0.5f + 12.f, s_Disp.y * 0.72f + ts.y + 12.f);
        s_Dl->AddRectFilled(a, b, IM_COL32(10, 10, 14, 200), 6.f);
        s_Dl->AddText(s_Font, 20.f, ImVec2(a.x + 12.f, a.y + 6.f), IM_COL32(255, 255, 255, 255), m_Toast.c_str());
    }
}

void NpcTagger::DrawWindow() {
    ImGui::SetNextWindowSize(ImVec2(620, 520), ImGuiCond_FirstUseEver);
    ImGui::PushFont(SDK()->GetImGuiBlackFont());
    const bool s_Open = ImGui::Begin("NPC TAGGER", &m_ShowWindow);
    ImGui::PushFont(SDK()->GetImGuiRegularFont());
    if (!s_Open) { ImGui::PopFont(); ImGui::End(); ImGui::PopFont(); return; }

    std::unique_lock<std::mutex> s_L(m_Mutex);
    const bool s_InLevel = !m_Scene.empty();
    if (s_InLevel) {
        Level& lv = CurrentLevelLocked();
        ImGui::Text("Level: %s", lv.display.c_str());
        ImGui::TextDisabled("%s", lv.scene.c_str());
    } else {
        ImGui::TextDisabled("No level loaded. Tags are saved per level.");
    }
    {
        ImGui::SetNextItemWidth(200.f);
        if (ImGui::BeginCombo("New tags go into", m_ActiveGroup.empty() ? "(no group)" : m_ActiveGroup.c_str())) {
            if (ImGui::Selectable("(no group)", m_ActiveGroup.empty())) m_ActiveGroup.clear();
            for (const GroupDef& g : m_Groups) if (ImGui::Selectable(g.name.c_str(), Lower(g.name) == Lower(m_ActiveGroup))) m_ActiveGroup = g.name;
            ImGui::EndCombo();
        }
    }

    if (m_Highlight.on) {
        ImGui::Separator();
        ImGui::TextColored(ImVec4(PaletteVec(m_Highlight.color).x, PaletteVec(m_Highlight.color).y, PaletteVec(m_Highlight.color).z, 1.f),
                           "Highlighting %s: %d NPC(s) here", HighlightLabel(m_Highlight).c_str(), static_cast<int>(m_HighlightKeys.size()));
        ImGui::SetNextItemWidth(160.f);
        ImGui::InputTextWithHint("##hlgroup", "group name", m_HlGroup, sizeof(m_HlGroup));
        ImGui::SameLine();
        if (ImGui::Button("Tag them all") && s_InLevel) { m_PendingTagMatches = true; m_PendingTagMatchesGroup = Trim(m_HlGroup); }
        ImGui::SameLine();
        if (ImGui::Button("Clear highlight")) { m_Highlight.on = false; m_Toast = "Highlight off"; m_ToastUntil = Clock::now() + std::chrono::seconds(2); }
        ImGui::Separator();
    }

    if (ImGui::BeginTabBar("npctagger_tabs")) {
        // ---- tagged in this level
        if (ImGui::BeginTabItem("Tagged here")) {
            if (s_InLevel) {
                Level& lv = CurrentLevelLocked();
                if (lv.tags.empty()) ImGui::TextWrapped("Nothing tagged in this level yet. Look at an NPC and press F9, or use the \"All NPCs\" tab.");
                {
                    const char* s_Prev = m_GroupFilter == "*" ? "All groups" : (m_GroupFilter.empty() ? "Ungrouped" : m_GroupFilter.c_str());
                    ImGui::SetNextItemWidth(200.f);
                    if (ImGui::BeginCombo("Show", s_Prev)) {
                        if (ImGui::Selectable("All groups", m_GroupFilter == "*")) m_GroupFilter = "*";
                        if (ImGui::Selectable("Ungrouped", m_GroupFilter.empty())) m_GroupFilter.clear();
                        for (const GroupDef& g : m_Groups) if (ImGui::Selectable(g.name.c_str(), m_GroupFilter == g.name)) m_GroupFilter = g.name;
                        ImGui::EndCombo();
                    }
                }
                if (ImGui::BeginTable("tagged", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
                                      ImVec2(0, ImGui::GetContentRegionAvail().y - (m_EditKey.empty() ? 4.f : 175.f)))) {
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 16.f);
                    ImGui::TableSetupColumn("Label / name");
                    ImGui::TableSetupColumn("Groups");
                    ImGui::TableSetupColumn("Outfit");
                    ImGui::TableSetupColumn("Dist", ImGuiTableColumnFlags_WidthFixed, 50.f);
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 120.f);
                    ImGui::TableHeadersRow();
                    for (Tag& t : lv.tags) {
                        if (m_GroupFilter.empty() && !t.groups.empty()) continue;
                        if (!m_GroupFilter.empty() && m_GroupFilter != "*") {
                            bool s_In = false;
                            for (const auto& g : t.groups) if (Lower(g) == Lower(m_GroupFilter)) s_In = true;
                            if (!s_In) continue;
                        }
                        ImGui::PushID(t.key.c_str());
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        const ImVec2 c = ImGui::GetCursorScreenPos();
                        ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(c.x, c.y + 3), ImVec2(c.x + 12, c.y + 15), PaletteCol(TagColorLocked(t)), 3.f);
                        ImGui::Dummy(ImVec2(12, 16));
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(t.label.c_str());
                        if (t.label != t.name) { ImGui::SameLine(); ImGui::TextDisabled("(%s)", t.name.c_str()); }
                        if (!t.note.empty()) ImGui::TextDisabled("%s", t.note.c_str());
                        ImGui::TableNextColumn();
                        {
                            std::string s_G;
                            for (size_t i = 0; i < t.groups.size(); ++i) s_G += (i ? ", " : "") + t.groups[i];
                            if (s_G.empty()) ImGui::TextDisabled("-"); else ImGui::TextUnformatted(s_G.c_str());
                        }
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(t.outfit.c_str());
                        ImGui::TableNextColumn();
                        bool s_Present = false;
                        float s_D = 0.f;
                        for (const auto& r : m_Rows) if (r.key == t.key) { s_Present = true; s_D = r.dist; break; }
                        if (s_Present) ImGui::Text("%.0f m", s_D); else ImGui::TextDisabled("-");
                        ImGui::TableNextColumn();
                        if (ImGui::SmallButton("Edit")) {
                            m_EditKey = t.key;
                            strncpy_s(m_EditLabel, t.label.c_str(), _TRUNCATE);
                            strncpy_s(m_EditNote, t.note.c_str(), _TRUNCATE);
                            std::string s_G;
                            for (size_t i = 0; i < t.groups.size(); ++i) s_G += (i ? ", " : "") + t.groups[i];
                            strncpy_s(m_EditGroups, s_G.c_str(), _TRUNCATE);
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Colour")) { t.color = (t.color + 1) % c_PaletteSize; SaveLocked(); }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Untag")) m_PendingUntagKeys.push_back(t.key);
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
                if (!m_EditKey.empty()) {
                    if (Tag* t = FindTagLocked(m_EditKey)) {
                        ImGui::Separator();
                        ImGui::Text("Edit: %s", t->name.c_str());
                        ImGui::InputText("Label", m_EditLabel, sizeof(m_EditLabel));
                        ImGui::InputText("Note", m_EditNote, sizeof(m_EditNote));
                        ImGui::InputTextWithHint("Groups", "comma separated, e.g. guards, vip", m_EditGroups, sizeof(m_EditGroups));
                        // quick toggles for existing groups
                        for (size_t gi = 0; gi < m_Groups.size(); ++gi) {
                            const std::string& gn = m_Groups[gi].name;
                            std::vector<std::string> s_Cur;
                            {
                                std::stringstream gs(m_EditGroups);
                                std::string x;
                                while (std::getline(gs, x, ',')) if (!Trim(x).empty()) s_Cur.push_back(Trim(x));
                            }
                            bool s_On = false;
                            for (const auto& x : s_Cur) if (Lower(x) == Lower(gn)) s_On = true;
                            if (gi) ImGui::SameLine();
                            ImGui::PushStyleColor(ImGuiCol_CheckMark, PaletteCol(m_Groups[gi].color));
                            if (ImGui::Checkbox(gn.c_str(), &s_On)) {
                                std::string s_New;
                                for (const auto& x : s_Cur) if (Lower(x) != Lower(gn)) s_New += (s_New.empty() ? "" : ", ") + x;
                                if (s_On) s_New += (s_New.empty() ? "" : ", ") + gn;
                                strncpy_s(m_EditGroups, s_New.c_str(), _TRUNCATE);
                            }
                            ImGui::PopStyleColor();
                        }
                        if (ImGui::Button("Save")) {
                            t->label = Trim(m_EditLabel).empty() ? t->name : std::string(m_EditLabel);
                            t->note = m_EditNote;
                            ApplyGroupEditLocked(*t, m_EditGroups);
                            SaveLocked();
                            SaveSessionLocked();
                            m_EditKey.clear();
                        }
                        ImGui::SameLine();
                        if (ImGui::Button("Cancel")) m_EditKey.clear();
                    } else m_EditKey.clear();
                }
            }
            ImGui::EndTabItem();
        }

        // ---- every active NPC in the level
        if (ImGui::BeginTabItem("All NPCs")) {
            if (s_InLevel) {
                ImGui::SetNextItemWidth(220.f);
                ImGui::InputTextWithHint("##filter", "filter by name or outfit", m_Filter, sizeof(m_Filter));
                ImGui::SameLine();
                ImGui::TextDisabled("%d active NPCs, nearest first", static_cast<int>(m_Rows.size()));
                const std::string f = Lower(Trim(m_Filter));
                if (ImGui::BeginTable("all", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable, ImVec2(0, 0))) {
                    ImGui::TableSetupColumn("Name");
                    ImGui::TableSetupColumn("Outfit");
                    ImGui::TableSetupColumn("Dist", ImGuiTableColumnFlags_WidthFixed, 50.f);
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 60.f);
                    ImGui::TableHeadersRow();
                    for (const auto& r : m_Rows) {
                        if (!f.empty() && Lower(r.name).find(f) == std::string::npos && Lower(r.outfit).find(f) == std::string::npos) continue;
                        ImGui::PushID(r.key.c_str());
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        if (r.key == m_AimedKey) ImGui::TextColored(ImVec4(1.f, 0.85f, 0.2f, 1.f), "> %s", r.name.c_str());
                        else if (!r.alive) ImGui::TextDisabled("%s (down)", r.name.c_str());
                        else ImGui::TextUnformatted(r.name.c_str());
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(r.outfit.c_str());
                        ImGui::TableNextColumn();
                        ImGui::Text("%.0f m", r.dist);
                        ImGui::TableNextColumn();
                        if (ImGui::SmallButton(r.tagged ? "Untag" : "Tag")) m_PendingToggleKeys.push_back(r.key);
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
            }
            ImGui::EndTabItem();
        }

        // ---- this session and every level
        if (ImGui::BeginTabItem("Session")) {
            ImGui::Text("Session %s", m_SessionStamp.c_str());
            ImGui::TextDisabled("Saved to Retail\\NpcTagger\\sessions\\session-%s.json", m_SessionStamp.c_str());
            ImGui::Separator();
            if (m_Session.empty()) ImGui::TextDisabled("No tags added or removed yet this session.");
            for (auto it = m_Session.rbegin(); it != m_Session.rend(); ++it) {
                ImGui::Text("%s  %-5s  %s  -  %s", it->time.c_str(), it->action.c_str(), it->name.c_str(), it->level.c_str());
            }
            ImGui::Separator();
            ImGui::Text("All saved tags (tags.json):");
            for (const auto& [s_Scene, lv] : m_Levels) {
                if (lv.tags.empty()) continue;
                if (ImGui::TreeNode(lv.scene.c_str(), "%s  (%d)", lv.display.c_str(), static_cast<int>(lv.tags.size()))) {
                    for (const Tag& t : lv.tags) {
                        ImGui::BulletText("%s%s%s", t.label.c_str(), t.label != t.name ? "  /  " : "", t.label != t.name ? t.name.c_str() : "");
                    }
                    ImGui::TreePop();
                }
            }
            ImGui::EndTabItem();
        }

        // ---- groups
        if (ImGui::BeginTabItem("Groups")) {
            ImGui::SetNextItemWidth(200.f);
            const bool s_Enter = ImGui::InputTextWithHint("##newgroup", "new group name", m_NewGroup, sizeof(m_NewGroup), ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if ((ImGui::Button("Add group") || s_Enter) && !Trim(m_NewGroup).empty()) {
                EnsureGroupLocked(Trim(m_NewGroup));
                m_NewGroup[0] = 0;
                SaveLocked();
            }
            ImGui::TextDisabled("A tagged NPC can be in several groups; its label uses the first group's colour.");
            std::string s_Delete;
            if (ImGui::BeginTable("groups", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 16.f);
                ImGui::TableSetupColumn("Group");
                ImGui::TableSetupColumn("Here", ImGuiTableColumnFlags_WidthFixed, 45.f);
                ImGui::TableSetupColumn("All", ImGuiTableColumnFlags_WidthFixed, 45.f);
                ImGui::TableSetupColumn("Labels", ImGuiTableColumnFlags_WidthFixed, 55.f);
                ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 190.f);
                ImGui::TableHeadersRow();
                for (GroupDef& g : m_Groups) {
                    ImGui::PushID(g.name.c_str());
                    int s_Here = 0, s_All = 0;
                    for (const auto& [k, lv] : m_Levels) for (const Tag& t : lv.tags) for (const auto& x : t.groups) if (Lower(x) == Lower(g.name)) { ++s_All; if (k == m_Scene) ++s_Here; }
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    const ImVec2 c = ImGui::GetCursorScreenPos();
                    ImGui::GetWindowDrawList()->AddRectFilled(ImVec2(c.x, c.y + 3), ImVec2(c.x + 12, c.y + 15), PaletteCol(g.color), 3.f);
                    ImGui::Dummy(ImVec2(12, 16));
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(g.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", s_Here);
                    ImGui::TableNextColumn();
                    ImGui::Text("%d", s_All);
                    ImGui::TableNextColumn();
                    if (ImGui::Checkbox("##show", &g.show)) SaveLocked();
                    ImGui::TableNextColumn();
                    if (ImGui::SmallButton("Colour")) { g.color = (g.color + 1) % c_PaletteSize; SaveLocked(); }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Use for new")) m_ActiveGroup = g.name;
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Delete")) s_Delete = g.name;
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            if (!s_Delete.empty()) {
                // removes the group from every tag (the NPCs stay tagged)
                for (auto& [k, lv] : m_Levels) for (Tag& t : lv.tags)
                    t.groups.erase(std::remove_if(t.groups.begin(), t.groups.end(), [&](const std::string& x) { return Lower(x) == Lower(s_Delete); }), t.groups.end());
                m_Groups.erase(std::remove_if(m_Groups.begin(), m_Groups.end(), [&](const GroupDef& x) { return Lower(x.name) == Lower(s_Delete); }), m_Groups.end());
                if (Lower(m_ActiveGroup) == Lower(s_Delete)) m_ActiveGroup.clear();
                if (Lower(m_GroupFilter) == Lower(s_Delete)) m_GroupFilter = "*";
                SaveLocked();
            }
            ImGui::EndTabItem();
        }

        // ---- settings
        if (ImGui::BeginTabItem("Settings")) {
            bool s_Changed = false;
            s_Changed |= ImGui::Checkbox("Show labels (F10)", &m_ShowLabels);
            s_Changed |= ImGui::Checkbox("Show boxes around tagged NPCs", &m_ShowBoxes);
            s_Changed |= ImGui::Checkbox("Show distance", &m_ShowDistance);
            s_Changed |= ImGui::Checkbox("Show \"F9: tag\" hint on the NPC in the crosshair", &m_ShowAimHint);
            s_Changed |= ImGui::Checkbox("F9 / F10 hotkeys", &m_HotkeysEnabled);
            ImGui::Checkbox("Click to tag (left click an NPC while this overlay is open)", &m_ClickToTag);
            s_Changed |= ImGui::SliderFloat("Max label distance (m)", &m_MaxLabelDistance, 10.f, 500.f, "%.0f");
            s_Changed |= ImGui::SliderFloat("Aim cone (degrees)", &m_AimConeDeg, 1.f, 20.f, "%.0f");
            if (s_Changed) {
                SetSettingBool("npctagger", "show_labels", m_ShowLabels);
                SetSettingBool("npctagger", "show_boxes", m_ShowBoxes);
                SetSettingBool("npctagger", "show_distance", m_ShowDistance);
                SetSettingBool("npctagger", "show_aim_hint", m_ShowAimHint);
                SetSettingBool("npctagger", "hotkeys", m_HotkeysEnabled);
                SetSettingDouble("npctagger", "max_label_distance", m_MaxLabelDistance);
                SetSettingDouble("npctagger", "aim_cone_deg", m_AimConeDeg);
            }
            ImGui::Separator();
            if (ImGui::Button("Reload tags.json now")) m_PendingReload = true;
            ImGui::SameLine();
            ImGui::TextDisabled("(also reloads by itself when the file changes on disk)");
            ImGui::TextDisabled("Tags: Retail\\NpcTagger\\tags.json (saved on every change)");
            ImGui::TextDisabled("Hotkey codes: mods.ini [npctagger] tag_key / label_key (Windows virtual-key codes)");
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    s_L.unlock();

    ImGui::PopFont();
    ImGui::End();
    ImGui::PopFont();
}

DEFINE_ZHM_PLUGIN(NpcTagger);
