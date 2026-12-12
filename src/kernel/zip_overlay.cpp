// Zip overlays: members of the game's archives replaced as the game opens them. The game reads its UI,
// string tables and data from zips (game:\media\ui.zip, the title update's update:\media.zip, ...); for a zip
// with overrides, a patched copy is built in Documents\fm2\cache\overlay (again when its inputs change) and
// that copy is opened instead. Overrides come from two places:
//   - built in (below): the main menu's X is Quit, with the game's own confirm pop-up
//   - built in: Custom Race in the Arcade menu (hooks/custom_race.cpp)
//   - mods: Documents\fm2\mods\<mod>\<zip path>\<member path>, e.g.
//       mods\MyMod\game\media\ui.zip\Flows\Forza.xml       (a file of the disc's ui.zip)
//       mods\MyMod\update\media.zip\UI\Flows\Options.xml   (a file of the title update's media.zip)
//     A file there replaces the member of that name, or is added. Mods apply in name order, after the built-in
//     changes; a mod folder starting with '_' or '.' is skipped.
//   - enabled DLC packs, the same way from <pack>\Media\DLCZips\overlay\<zip path>\<member path>, before the mods
//     (a mod package whose flows switch on and off with it: Roguelike Career)
// Members we change are stored (not compressed); the rest are copied byte for byte. FM2_NO_OVERLAY=1 opens
// the original zips (no built-in changes, no mods).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "hooks/custom_race.h"
#include "kernel/runtime.h"
#include "kernel/vfs.h"
#include "log.h"
#include "settings.h"
#include "zip.h"

namespace fs = std::filesystem;

namespace
{
std::string Lower(std::string s)
{
    for (char& c : s)
        c = char(tolower(uint8_t(c)));
    std::replace(s.begin(), s.end(), '\\', '/');
    return s;
}

// ---- built-in: X on the main menu is Quit ----------------------------------------------------------------
//
// The X button opened the Xbox Live Marketplace, which never answers here (the game sat on a loading
// screen). The main menu footer (P_MAI_Footer.lua, compiled; this is its source with onX changed) now fires
// FM2Quit, which the main menu's flow (Forza.xml) answers with the game's confirm pop-up; Yes calls
// Game:ShowMarketplace(), whose native the quit hook replaces (src/hooks/quit_button.cpp). The button's
// label is IDS_Marketplace in each loadnewprofile_Flow.str, rewritten to "Quit" in that language.

const char kFooter[] = R"lua(
self.onInitialize = function(self)
    if not ProfileManager:IsFakeGamerProfile(Lobby.activePlayer.profile.port) then
        HelpButtonTexts.X = "{colour='255 255 255 255'}[UI.StringTables.loadnewprofile_Flow.IDS_Marketplace]"
        self:registerForEvent(scene.LoggedInPlayerInput, "x_press", self.onX)
    end
    self.parent.refreshComponent = function(self)
        self["C_MAI_Help Text"]["Help Text"].DataBoundText:set("mDataString", self.mHelpTextDataString)
    end
    self.parent.onUpdate = function(self)
        self:refreshComponent()
        self.onUpdate = nil
    end
end

self.onX = function(self)
    Scene:fireControlEvent("Alt2")
    UI:fireEvent("FM2Quit")
end
)lua";

// Into the main menu's branch (after its Options choice), and the pop-up's scene into the menu's package.
const char kQuitChoice[] = R"xml(
            <choice event="FM2Quit">
                <popup path="GAME:\Media\UI\Scenes\PopUp_Message.xgf">
                    PopupTitle = UI.StringTables.LiveCircuitRace_flow.IDS_AreYouSure
                    PopupMessage = UI.StringTables.LiveCircuitRace_flow.IDS_AreYouSure_Msg
                    HelpButtonTexts =
                    {
                        A = "{colour='255 255 255 255'}[UI.Strings.IDS_Yes]",
                        B = "{colour='255 255 255 255'}[UI.Strings.IDS_Cancel]"
                    }
                </popup>
                <logic>
                    Game:ShowMarketplace()
                </logic>
            </choice>)xml";
const char kPopupPackage[] = R"xml(
            <scene path="GAME:\Media\UI\Scenes\PopUp_Message.xgf"/>
            <package name="GAME:\Media\UI\Scenes\PopUp_Message.xgf"/>)xml";

bool InsertAfter(std::string& s, const std::string& anchor, size_t from, const std::string& text, size_t* at = nullptr)
{
    const size_t i = s.find(anchor, from);
    if (i == std::string::npos)
        return false;
    s.insert(i + anchor.size(), text);
    if (at)
        *at = i;
    return true;
}

bool RaceNowOn(); // --racenow (below)

bool PatchForzaFlow(std::vector<uint8_t>& data)
{
    std::string s(data.begin(), data.end());
    if (RaceNowOn())
    {
        const std::string start = R"(<flow path="game:\Media\ui\Flows\StartScreen.xml" keephistory="true"/>)";
        const std::string listed = R"(<flow path="game:\media\ui\flows\startscreen.xml"/>)";
        const size_t at = s.find(start);
        if (at != std::string::npos && s.find(listed) != std::string::npos)
        {
            s.replace(at, start.size(), R"(<flow path="game:\Media\ui\Flows\RaceNow.xml" keephistory="true"/>)");
            s.insert(s.find(listed), std::string(R"(<flow path="game:\media\ui\flows\racenow.xml"/>)") + "\n            ");
            Log("racenow: the boot flow goes straight to the race");
        }
        else
            Log("racenow: the boot flow's start screen was not found; booting normally");
    }
    // The main menu flow: the "invite" flow's branch ends with the Options choice.
    const size_t menu = s.find("<flow label=\"invite\">");
    if (menu == std::string::npos || s.find("FM2Quit") != std::string::npos)
        return false;
    const size_t options = s.find("<flow path=\"game:\\Media\\ui\\Flows\\Options.xml\"/>", menu);
    if (options == std::string::npos || !InsertAfter(s, "</choice>", options, kQuitChoice))
        return false;
    // MainMenuCore loads the main menu's scenes: the pop-up's scene too.
    const size_t core = s.find("<package name=\"MainMenuCore\">");
    if (core == std::string::npos || !InsertAfter(s, "p_mai_footer.lua\"/>", core, kPopupPackage))
        return false;
    data.assign(s.begin(), s.end());
    return true;
}

// ---- built-in: Options > Graphics (hooks/graphics_menu.cpp) -----------------------------------------------
//
// A category after the controller's: its row is one more SELECTed onto the flow's own category queries, and its scene
// is a copy of the HUD options scene (scrolling spinner rows). The copy's rows are bound to Lua data instead of the
// profile. Each replacement keeps the string's length (the scene's strings are read back by position), the SQL's
// padded with spaces.
// (Text in the flow's <strings> would be ignored: the flow's strings are read from the string tables.)
const char kGraphicsQuery[] = R"lua(
			UI.Strings.IDS_Graphics = "Graphics"
			UI.Strings.IDS_GraphicsOptions_Help = "Graphics Settings."
			UI.Strings.IDS_Help_Resolution = "The size the game renders at: your display's own modes from 1280 x 720 up."
			UI.Strings.IDS_Help_Aspect = "Forces a picture shape. Auto follows the resolution. Wider than 16:9 is experimental: the HUD stays in the centre and some objects at the sides can pop in late."
			UI.Strings.IDS_Help_DisplayMode = "Windowed is a normal window. Fullscreen fills the display without changing its mode."
			UI.Strings.IDS_Help_Msaa = "Smooths the edges of objects as they are drawn. Each step costs GPU time; 4x is a good balance. A change builds the game's pipelines again, so the next few minutes can stutter."
			UI.Strings.IDS_Help_Smaa = "Smooths every edge in the finished picture, including fences, trees and crowds that MSAA misses. Works with any MSAA level."
			UI.Strings.IDS_Help_Anisotropy = "Keeps road and ground textures sharp when seen at a low angle, ahead of the car."
			UI.Strings.IDS_Help_Upscaler = "How a lower render scale is brought back to full size. FSR 1 is fastest. FSR 3 (in place of MSAA) rebuilds the 3D picture over several frames: sharper, but it costs time every frame and can be slower than no upscaling. FSR 4: AMD RX 7000/9000. Please report how FSR 3 runs for you."
			UI.Strings.IDS_Help_FrameGen = "Experimental. Shows a made-up frame between real ones in races. Needs FSR 3 or FSR 4 above, and a restart of the game. Large overhead: the real frame rate drops by a third to a half, so it may look no smoother, and the controls respond later. Please report how it runs for you."
			UI.Strings.IDS_Help_RenderScale = "Renders the game at fewer pixels and upscales it with the Upscaling method above. Lower is faster on weak graphics cards."
			UI.Strings.IDS_Help_Sharpening = "AMD CAS-style sharpening on the final picture, at any render scale. Almost free."
			UI.Strings.IDS_Help_MaxFps = "The frame rate cap. The game's physics run at this rate too, so very high caps need a fast CPU."
			UI.Strings.IDS_Help_Vsync = "Waits for the display's refresh: no tearing, slightly more input lag. The refresh rate also limits the frame rate."
			UI.Strings.IDS_Help_LowPerformance = "For older CPUs. Turns off renderer optimisations that speed up modern PCs but slow down old ones."
			UI.Strings.IDS_Help_VertexArena = "Keeps the game's large vertex buffers in video memory. Leave it on unless a developer tells you otherwise. Takes effect the next time the game starts."
			UI.Strings.IDS_Help_HideShaderOverlay = "The box in the top left that shows shaders being compiled. Hiding it doesn't stop the compiling."
			FM2OptionCategories = function(sql)
				return DB:execute("SELECT * FROM (" .. sql .. " UNION ALL SELECT 99, 'GraphicsOptions', 'Graphics', 4, 99) ORDER BY CASE WHEN CatId=99 THEN 6.5 ELSE CatId END")
			end
)lua";

const char kGraphicsChoice[] = R"xml(
		<choice event="GraphicsOptions">
            <scene path="GAME:\Media\UI\Scenes\P_Scenes\P_OPT\P_OPT_GFXOptions.xgf">
				SceneTitle = UI.Strings.IDS_Graphics
				--FM2GRAPHICS
				HelpButtonTexts =
				{
					B = "{colour='255 255 255 255'}[UI.Strings.IDS_Back]",
				}
            </scene>
			<logic>
				UI:fireControlEvent("PreviousCancel")
			</logic>
			<GoToStart/>
		</choice>

		)xml";

bool PatchOptionsFlow(std::vector<uint8_t>& data)
{
    std::string s(data.begin(), data.end());
    if (s.find("GraphicsOptions") != std::string::npos)
        return false;
    const std::string query = "OptionCategories = DB:execute(";
    size_t count = 0;
    for (size_t at = s.find(query); at != std::string::npos; at = s.find(query, at + 1), count++)
        s.replace(at, query.size(), "OptionCategories = FM2OptionCategories(");
    const std::string title = "UI.Strings.SceneTitle = UI:getLocDisplayString(";
    const size_t titleAt = s.find(title), titleEnd = titleAt == std::string::npos ? titleAt : s.find_first_of("\r\n", titleAt);
    const size_t enter = s.find("UI.Flow.SceneTitle = \"[UI.Strings.IDS_Options]\"");
    if (!count || titleEnd == std::string::npos || enter == std::string::npos ||
        s.find("<choice event=\"HUDOptions\">") == std::string::npos)
    {
        Log("overlay: the Options flow isn't as expected: no Graphics options");
        return false;
    }
    s.insert(titleEnd, " end");
    s.insert(titleAt, "if UI.Flow.OptionCategory == \"GraphicsOptions\" then UI.Strings.SceneTitle = UI.Strings.IDS_Graphics else ");
    s.insert(s.find("<choice event=\"HUDOptions\">"), kGraphicsChoice);
    s.insert(enter, kGraphicsQuery);
    data.assign(s.begin(), s.end());
    return true;
}

// --racenow (main.cpp): boot straight into a race. Flows/Forza.xml runs Flows/RaceNow.xml (added below) in
// place of the start screen, and the race flow starts the race at once: the 3-2-1 scene (I_321_Go.xgf) ends by
// calling Game:StartGame() (its onEndOfSlide, I_321_Go.lua); a logic block in its place calls it straight away.
bool RaceNowOn()
{
    static const bool on = getenv("FM2_RACENOW") != nullptr;
    return on;
}

bool RaceNowNoCountdown()
{
    return RaceNowOn() && !getenv("FM2_RACENOW_COUNTDOWN");
}

// The boot flow: the start screen's work without its scene (profile of controller 0), then what the Arcade
// menus do for an Exhibition race (ArcadeMenu.xml, Arcade.xml, LiveCarSelect.xml, PopupAssists.xml) with no
// scene shown, then Arcade.xml's launch: RequestGame, LaunchSinglePlayerGame, the loading screen, the race.
std::string RaceNowFlow()
{
    auto env = [](const char* name, int fallback) {
        const char* v = getenv(name);
        return std::to_string(v ? atoi(v) : fallback);
    };
    std::string f = R"xml(<flow>
    <resource>
        <package name="racenowpackage" useHeap="fixed">
            <flow path="GAME:\Media\UI\Flows\LoadGame.xml"/>
            <scene path="GAME:\Media\UI\Scenes\P_Scenes\P_LOA\P_LOA_LoadingScreen.xgf"/>
            <package name="GAME:\Media\UI\Scenes\P_Scenes\P_LOA\P_LOA_LoadingScreen.xgf"/>
            <flow path="GAME:\Media\UI\Flows\ExhibitionCircuitRace.xml"/>
            <package name="CarTextures"/>
        </package>
    </resource>
    <setloadedpackage name="racenowpackage"/>
    <!-- The start screen's start-up work (StartScreen.xml: the game is initialised from a scene's onUpdate,
         and renders only while a scene is up), hosted by the loading screen, which then moves on by itself. -->
    <scene path="GAME:\Media\UI\Scenes\P_Scenes\P_LOA\P_LOA_LoadingScreen.xgf" fadein="0" fadeout="0">
        <onEnter>
            ProfileManager:RegisterErrorFlows( "", "" )
            MultiscreenConfig:EnableJoin()
            RaceNowUpdates = 0
            pcall(error, "racenow: start-up scene")
        </onEnter>
        <onUpdate>
            Lobby:SetGameInitialized()
            Game:IgnoreRenderSwap(false)
            RaceNowUpdates = RaceNowUpdates + 1
            if RaceNowUpdates == 3 then
                UI.Flow.LastInputControllerIndex = 0
                pcall(error, "racenow: leaving the start-up scene")
                UI:flowProcess()
            end
        </onUpdate>
    </scene>
    <logic>
        pcall(error, "racenow: loading the profile")
        MultiscreenConfig:DisableJoin()
        UI.Flow.pauseTimeTrigger = true
    </logic>
    <flow path="game:\Media\ui\Flows\LoadNewProfile.xml" />
    <logic>
        UI.Flow.pauseTimeTrigger = false
        pcall(error, "racenow: profile loaded, setting the race up")
        Lobby:SetSinglePlayer()
        Lobby.gameOptions:InitSinglePlayerDefaults()
        Lobby:SetLeaderboardModeArcade()
        UI.Flow.IsArcadeMode = true
        UI.Flow.GamePath = "Arcade"

        local raceIndex = @RACE@
        local classId = @CLASS@
        local carId = @CAR@
        local prefix = ProfileManager.activePlayerProfile.TablePrefix

        -- The race: the Arcade track list's order (Arcade.xml)
        local races = DB:execute("SELECT Races.id AS RaceId FROM Races, Events, Tracks WHERE Events.GameTypeId = 0 AND Events.id = Races.EventId AND Races.TrackId = Tracks.id ORDER BY Events.Level, Races.RaceNumber")
        if raceIndex + 1 &gt; races.recordCount then raceIndex = 0 end
        local raceId = races:getValue(raceIndex + 1, "RaceId", false)
        Lobby.gameOptions.ArcadeEvent = raceId
        local event = DB:execute("SELECT * FROM Races, Events WHERE Races.id = " .. raceId .. " AND Races.EventId = Events.id")
        Lobby.gameOptions.ModeRaceNumber = event:getValue(1, "ModeRaceNumber", false)
        Lobby.gameOptions.Track = DB:execute("SELECT TrackId FROM Races WHERE Races.id = " .. raceId):getValue(1, "TrackId", false)
        Lobby.gameOptions.CarModel = Lobby.E_OPTION_VALUE_ANY

        -- The car: the class's lowest Performance Index car (Data_Car, as LiveCarSelect.xml checks it); the
        -- menu's own list comes from a native query (garage:GetArcadeCarListAsync), so locked cars count too
        Lobby.activePlayer.carClass = classId
        if carId &lt; 0 then
            local cars = DB:execute("SELECT Id FROM Data_Car WHERE ClassID=" .. classId .. " ORDER BY PerformanceIndex")
            if cars.recordCount == 0 then
                cars = DB:execute("SELECT Id FROM Data_Car ORDER BY PerformanceIndex")
            end
            carId = cars:getValue(1, "Id", false)
        end
        Lobby.activePlayer.stockModelId = carId
        Lobby.activePlayer.carColor = 0
        Lobby.activePlayer:OnCarSelect()

        -- Assists as the profile has them (PopupAssists.xml)
        Lobby.activePlayer.Choices.AssistSuggestedLine = ProfileManager.Arcade.SuggestedLine
        Lobby.activePlayer.Choices.AssistBraking = ProfileManager.Arcade.ABS
        Lobby.activePlayer.Choices.AssistTraction = ProfileManager.Arcade.TCS
        Lobby.activePlayer.Choices.AssistStability = ProfileManager.Arcade.STM
        Lobby.activePlayer.Choices.AssistShifting = ProfileManager.Arcade.Shifting
        Lobby.gameOptions.DamageType = 0
        Lobby.gameOptions.TiresAndFuel = 0
        -- FM2_RACENOW_AI=1 (payload ai=1): the game's own driver AI races the player's car, as Career's "Hire Driver"
        -- does (CareerCircuitRace.xml): the most skilled free driver in AIPlayers.
        if @AI@ ~= 0 then
            local ok, err = pcall(function()
                local ai = DB:execute("SELECT Id FROM AIPlayers WHERE isUsed = 0 ORDER BY UISkill DESC")
                local aiId = ai:getValue(1, "Id", false)
                Lobby.activePlayer.aiDriverId = aiId
                pcall(error, "racenow: AI driver " .. tostring(aiId) .. " chosen (the car takes it at the start)")
            end)
            if not ok then pcall(error, "racenow: AI driver failed: " .. tostring(err)) end
        end
        pcall(error, "racenow: race " .. tostring(raceId) .. ", track " .. tostring(Lobby.gameOptions.Track) .. ", class " .. tostring(classId) .. ", car " .. tostring(carId))
    </logic>
    @WAITSCENE@
    <event Name="RequestGame" GameType="ArcadeCircuitRace"/>
    <logic>
        pcall(error, "racenow: launching")
        Lobby:LaunchSinglePlayerGame()
    </logic>
    <flow>
        <background />
        <flow path="GAME:\Media\UI\Flows\LoadGame.xml"/>
        <flow path="GAME:\Media\UI\Flows\ExhibitionCircuitRace.xml" keephistory="false"/>
    </flow>
    <logic>
        Lobby:ExitLobby()
    </logic>
</flow>
)xml";
    auto put = [&](const char* key, const std::string& value) {
        for (size_t at; (at = f.find(key)) != std::string::npos;)
            f.replace(at, strlen(key), value);
    };
    put("@RACE@", env("FM2_RACENOW_RACE", 0));
    put("@AI@", env("FM2_RACENOW_AI", 0));
    put("@CLASS@", env("FM2_RACENOW_CLASS", 1));
    put("@CAR@", env("FM2_RACENOW_CAR", -1));
    // FM2_RACENOW_WAIT=<updates> (experiment, 16 Nov 2026): the loading screen stays up for that many updates between
    // setting the race up and launching it. The shortcut launches about 0.3 s after the profile loads; some launches
    // then stay on the loading screen for ever (no track file is read). Does more time before the launch cure that?
    const int wait = getenv("FM2_RACENOW_WAIT") ? atoi(getenv("FM2_RACENOW_WAIT")) : 30; // 30: 0 of 10 launches stuck, against 8 of 10 with 0
    put("@WAITSCENE@", wait <= 0 ? std::string() : R"xml(<scene path="GAME:\Media\UI\Scenes\P_Scenes\P_LOA\P_LOA_LoadingScreen.xgf" fadein="0" fadeout="0">
        <onEnter>
            RaceNowWait = 0
            pcall(error, "racenow: waiting before the launch")
        </onEnter>
        <onUpdate>
            RaceNowWait = RaceNowWait + 1
            if RaceNowWait == )xml" + std::to_string(wait) + R"xml( then
                UI:flowProcess()
            end
        </onUpdate>
    </scene>)xml");
    return f;
}

bool PatchRaceFlowCountdown(std::vector<uint8_t>& data)
{
    std::string s(data.begin(), data.end());
    // --racenow: no starting grid either. Its scene (I_PRE_All_Modes.xgf) is the race's pre-start menu; what
    // follows it runs Game:HandleMenuOption(choice) and, for "StartRace", Game:Unpause(). Both, straight away.
    if (RaceNowOn())
    {
        const size_t grid = s.find(R"(<scene path="GAME:\Media\UI\Scenes\I_Scenes\I_PRE\I_PRE_All_Modes.xgf">)");
        const size_t start = grid == std::string::npos ? grid : s.find(R"(<choice event="StartRace">)", grid);
        const size_t end = start == std::string::npos ? start : s.find("</branch>", start);
        // FM2_RACENOW_AI: the race is loaded here, so the player's car exists and takes the AI driver, as after
        // Career's "Hire Driver" (setAIDriverId, then the runtime re-init of the hired driver).
        const char* ai = getenv("FM2_RACENOW_AI");
        const std::string hire = ai && atoi(ai) ? std::string(
            "        local id = Lobby.activePlayer.aiDriverId\n"
            "        if id and id ~= 0 then\n"
            "            local ok, err = pcall(function() Lobby.activePlayer:getCar():setAIDriverId(id) end)\n"
            "            pcall(error, \"racenow: car setAIDriverId(\" .. tostring(id) .. \") \" .. (ok and \"ok\" or tostring(err)))\n"
            "            ok, err = pcall(function() GameLib:RuntimeReInitCareerHireFireDriver() end)\n"
            "            pcall(error, \"racenow: hired-driver re-init \" .. (ok and \"ok\" or tostring(err)))\n"
            "        end\n") : std::string();
        if (end != std::string::npos)
            s.replace(grid, end + 9 - grid,
                "<logic>\n" + hire + "        UI.Flow.SelectedOption = \"StartRace\"\n        Game:HandleMenuOption(\"StartRace\")\n"
                "        Game:Unpause()\n    </logic>");
        else
            Log("racenow: the race flow's starting grid was not found; it stays");
    }
    const size_t at = s.find(R"(<scene path="GAME:\Media\UI\Scenes\I_Scenes\I_321\I_321_Go.xgf" fadein)");
    if (at == std::string::npos)
        return false;
    const size_t end = s.find("</scene>", at);
    if (end == std::string::npos)
        return false;
    s.replace(at, end + 8 - at,
        "<logic>\n            UI.Storage.GameCanPause = false\n            UI.Storage.FadeHUDCountdownIn = true\n"
        "            Game:StartGame()\n        </logic>");
    data.assign(s.begin(), s.end());
    return true;
}

// Same-length replacement of every occurrence (NUL-delimited strings in the scene's table); false if there is none.
bool ReplaceSame(std::vector<uint8_t>& d, std::string from, std::string to)
{
    if (to.size() > from.size())
        return false;
    to.resize(from.size(), ' ');
    bool found = false;
    for (auto it = std::search(d.begin(), d.end(), from.begin(), from.end()); it != d.end(); it = std::search(it + 1, d.end(), from.begin(), from.end()))
    {
        std::copy(to.begin(), to.end(), it);
        found = true;
    }
    return found;
}

constexpr const char* kGraphicsScene = "Scenes/P_Scenes/P_OPT/P_OPT_GFXOptions.xgf";
constexpr const char* kGraphicsBehavior = "Behaviors/Components/P_Comp/P_OPT_GFXOptionsBehavior.lua";

bool MakeGraphicsScene(std::vector<uint8_t>& d)
{
    return ReplaceSame(d, "ProfileManager.activePlayerProfile.profileOptionsPropBag.Main", "FM2GraphicsOptionValuesOfTheGraphicsScreenInTheOptionsMenu___") &&
        ReplaceSame(d, "SELECT * FROM GameOptionValues, GameOptionMap WHERE ValueId=GameOptionValues.Id AND OptionId=[Table.Id] ORDER BY Value", "[Table.ValuesSql]") &&
        ReplaceSame(d, "P_OPT_HUDOptionsBehavior", "P_OPT_GFXOptionsBehavior");
}

// The category's icon: the multiscreen icon (three monitors) with only the middle monitor left, its other blocks made
// transparent in place. The texture is 500x400 DXT5 (tools/xds.py has the same tiling); DXT5's first 8 bytes are alpha.
constexpr const char* kGraphicsIcon = "UI/textures/P_Map/P_OPT/P_OPT_ICON_GraphicsOptions.xds";

bool MakeGraphicsIcon(std::vector<uint8_t>& icon)
{
    if (!ReadZipMember(GameDir() / "Media" / "UI" / "Textures.zip", "P_Map/P_OPT/P_OPT_ICON_multiscreen.xds", icon) || icon.size() < 52)
        return false;
    constexpr uint32_t kBlocksW = 125, kBlocksH = 100, kPitch = 128, kLog = 4;
    for (uint32_t y = 0; y < kBlocksH; y++)
    {
        const uint32_t macroY = ((y >> 5) * (kPitch >> 5)) << (kLog + 7), microY = ((y & 6) << 2) << kLog;
        const uint32_t row = macroY + ((microY & ~0xFu) << 1) + (microY & 0xF) + ((y & 8) << (3 + kLog)) + ((y & 1) << 4);
        for (uint32_t x = 0; x < kBlocksW; x++)
        {
            if (x >= 28 && x < 95)
                continue; // the middle monitor
            const uint32_t macroX = (x >> 5) << (kLog + 7), microX = (x & 7) << kLog;
            const uint32_t o = row + macroX + ((microX & ~0xFu) << 1) + (microX & 0xF);
            const size_t at = 52 + size_t(((o & ~0x1FFu) << 3) + ((o & 0x1C0) << 2) + (o & 0x3F) + ((y & 16) << 7) + ((((y & 8) >> 2) + (x >> 3) & 3) << 6));
            if (at + 8 <= icon.size())
                std::fill(icon.begin() + ptrdiff_t(at), icon.begin() + ptrdiff_t(at + 8), uint8_t(0));
        }
    }
    return true;
}

// The HUD options' behaviour (compiled; this is its source) without its All Off, reporting what was chosen.
const char kGraphicsBehaviorLua[] = R"lua(
self.onInitialize = function(self)
    owner = self:getOwner()
    owner.refreshComponent = function(self)
        self.mInput = self:getObjectByPath(self.mInputPath, true)
        self.ScrollingList.mInput = self.mInput
        self:registerForEvent(self.mInput, "cancel_press", self.onExit)
        self.onUpdate = nil
    end
    owner.onSave = function(self)
        Presentation.scene["Anark Lua Library"]:Apply()
        local v = FM2GraphicsOptionValuesOfTheGraphicsScreenInTheOptionsMenu___
        pcall(error, "FM2GFX " .. v.Resolution .. " " .. v.Aspect .. " " .. v.DisplayMode .. " " .. v.Msaa .. " " .. v.Smaa .. " " .. v.Anisotropy .. " " ..
            v.RenderScale .. " " .. v.Sharpening .. " " .. v.MaxFps .. " " .. v.Vsync .. " " .. v.LowPerformance .. " " .. v.VertexArena .. " " .. v.HideShaderOverlay .. " " .. v.Upscaler .. " " .. v.FrameGen, 0)
    end
    owner.onExit = function(self)
        self:onSave()
        UI:flowProcess()
    end
    owner.onUpdate = owner.refreshComponent
end
)lua";

// The X button's label word, and "Quit" in the same language (no longer than it).
struct Word
{
    const char* table;
    const char16_t* marketplace;
    const char16_t* quit;
};
const Word kWords[] = {
    { "en", u"Marketplace", u"Quit" },      { "it", u"Marketplace", u"Esci" },    { "de", u"Marktplatz", u"Beenden" },
    { "fr", u"Marché", u"Sortir" },     { "es", u"Bazar", u"Salir" },         { "jp", u"マーケットプレース", u"終了" },
    { "ko", u"마켓플레이스", u"종료" }, { "chs", u"卖场", u"退出" },
    { "cht", u"賣場", u"離開" }, { "pl", u"Rynek usług", u"Wyjdź" }, { "cz", u"Tržiště", u"Konec" },
    { "hu", u"Piactér", u"Kilépés" },
};

std::vector<uint8_t> Utf16Be(const char16_t* s)
{
    std::vector<uint8_t> out;
    for (; *s; s++)
        out.push_back(uint8_t(*s >> 8)), out.push_back(uint8_t(*s));
    return out;
}

// An LSB2 string table (big-endian UTF-16): the whole string `from` (NULs on both sides) becomes `to`
// padded with NULs, so no offset in the table moves.
bool PatchTable(std::vector<uint8_t>& t, const char16_t* from, const char16_t* to)
{
    const std::vector<uint8_t> a = Utf16Be(from), b = Utf16Be(to);
    if (b.size() > a.size())
        return false;
    for (size_t i = 2; i + a.size() + 2 <= t.size(); i += 2)
        if (!t[i - 2] && !t[i - 1] && !memcmp(&t[i], a.data(), a.size()) && !t[i + a.size()] && !t[i + a.size() + 1])
        {
            std::fill(t.begin() + ptrdiff_t(i), t.begin() + ptrdiff_t(i + a.size()), uint8_t(0));
            std::copy(b.begin(), b.end(), t.begin() + ptrdiff_t(i));
            return true;
        }
    return false;
}

// ---- built-in: PC wording ------------------------------------------------------------------------------
//
// The game's text talks about "your Xbox 360 console", its hard drive, memory units and Dashboard, Xbox LIVE and
// System Link. Those phrases are rewritten for a PC (PC, FM2 Live, LAN) in every string of each language's string
// tables: the disc's media/stringtables/<lang>.zip and the title update's stringtables/<lang>/ in media.zip.
// The phrases are tools/pcwording/rules/<LANG>.json, compiled into pc_wording.inc by tools/pcwording/gen.py
// (tools/pcwording/check.py checks them). Each replacement keeps a string's length or shortens it, so a string
// is rewritten in place and padded with NULs. Car names, livery decals and bios are left as they are.
struct Phrase
{
    const char16_t* from;
    const char16_t* to;
};
struct PcLanguage
{
    const char* lang;
    const Phrase* phrases;
    size_t count;
};
#include "kernel/pc_wording.inc"

// Tables whose text stays as it is: car and decal names, and bios, name the real Xbox 360 race car.
bool PcWordingSkips(const std::string& member)
{
    for (const char* t : { "data_car.str", "livery_decals.str", "aiplayers.str", "list_carmake.str" })
        if (member.size() >= strlen(t) && member.compare(member.size() - strlen(t), strlen(t), t) == 0)
            return true;
    return false;
}

// Every NUL-ended UTF-16BE string of an LSB2 table in language `lang` that holds one of its phrases: rewritten in place.
bool PcWording(std::vector<uint8_t>& t, const std::string& lang, const std::string& member)
{
    const PcLanguage* language = nullptr;
    for (const PcLanguage& l : kPcLanguages)
        if (lang == l.lang)
            language = &l;
    if (!language || PcWordingSkips(member) || t.size() < 4 || memcmp(t.data(), "LSB2", 4) != 0)
        return false;
    bool changed = false;
    size_t start = 0;
    for (size_t i = 0; i + 1 < t.size(); i += 2)
    {
        if (t[i] || t[i + 1])
            continue;
        if (i > start)
        {
            std::u16string s;
            for (size_t j = start; j < i; j += 2)
                s += char16_t(t[j] << 8 | t[j + 1]);
            const size_t len = s.size();
            bool hit = false;
            for (const Phrase& p : std::span(language->phrases, language->count))
                for (size_t at = s.find(p.from); at != s.npos; at = s.find(p.from, at))
                {
                    s.replace(at, std::char_traits<char16_t>::length(p.from), p.to);
                    at += std::char_traits<char16_t>::length(p.to);
                    hit = true;
                }
            if (hit && s.size() <= len)
            {
                std::fill(t.begin() + ptrdiff_t(start), t.begin() + ptrdiff_t(i), uint8_t(0));
                for (size_t j = 0; j < s.size(); j++)
                    t[start + 2 * j] = uint8_t(s[j] >> 8), t[start + 2 * j + 1] = uint8_t(s[j]);
                changed = true;
            }
        }
        start = i + 2;
    }
    return changed;
}

// ---- built-in: louder exhaust --------------------------------------------------------------------------
//
// With the launcher's car sound mix on, each car's exhaust is scaled as its audio tuning zip opens: the
// exhaust's loop volumes (HarmonicTuning: <ExhaustL>/<ExhaustR> Loop volume="...", apart from EngineA/B).
// Above 1 still gets louder. The turbo is made louder in its samples instead (audio/car_sound.cpp): its
// level here (DSPTuning's TurboVolume) is capped at full volume by the game.
constexpr const char* kHarmonicZip = "media/audio/cars/engines/harmonictuning.zip";

// The exhaust's scale (1 = the game's own; 1 with the mix off).
float ExhaustScale()
{
    const Settings& s = GetSettings();
    return s.carSoundMix ? std::clamp(s.exhaustVolume, 0u, 400u) / 100.0f : 1.0f;
}

// Every attr="number" in s[from, to) times `scale`; the count changed.
int ScaleAttr(std::string& s, size_t from, size_t to, const std::string& attr, float scale)
{
    const std::string key = attr + "=\"";
    int n = 0;
    for (size_t at = s.find(key, from); at != s.npos && at < to; at = s.find(key, at))
    {
        const size_t v = at + key.size(), end = s.find('"', v);
        if (end == s.npos)
            break;
        char text[32];
        snprintf(text, sizeof(text), "%f", strtof(s.c_str() + v, nullptr) * scale);
        s.replace(v, end - v, text);
        to += strlen(text) - (end - v);
        at = v;
        n++;
    }
    return n;
}

bool ScaleCarSound(const std::string& zip, std::vector<uint8_t>& data)
{
    const float exhaust = ExhaustScale();
    std::string s(data.begin(), data.end());
    int n = 0;
    if (zip == kHarmonicZip && exhaust != 1.0f)
        for (const char* side : { "<ExhaustL", "<ExhaustR" })
            for (size_t at = s.find(side); at != s.npos; at = s.find(side, at + 1))
            {
                const size_t end = s.find(std::string("</") + (side + 1), at);
                if (end == s.npos)
                    break;
                n += ScaleAttr(s, at, end, " volume", exhaust);
            }
    if (!n)
        return false;
    data.assign(s.begin(), s.end());
    return true;
}

// Built-in changes to one member: true if it was changed. `zip` is the zip's path under its root
// ("media/ui.zip"), `member` the member's lowercase name.
bool BuiltIn(const std::string& zip, const std::string& member, std::vector<uint8_t>& data)
{
    const bool customRace = CustomRacePatch(zip, member, data); // hooks/custom_race.cpp
    if (zip == kHarmonicZip)
        return ScaleCarSound(zip, data);
    if (zip.size() >= 9 && zip.compare(zip.size() - 9, 9, "media.zip") == 0)
    {
        if (member == "ui/flows/options.xml")
            return PatchOptionsFlow(data);
        if (member == "ui/behaviors/components/p_comp/p_mai/p_mai_footer.lua")
        {
            data.assign(kFooter, kFooter + sizeof(kFooter) - 1);
            return true;
        }
        bool changed = false;
        if (member.rfind("stringtables/", 0) == 0 && member.find('/', 13) != std::string::npos)
            changed = PcWording(data, member.substr(13, member.find('/', 13) - 13), member) || customRace;
        if (member.rfind("stringtables/", 0) == 0 && member.find("/loadnewprofile_flow.str") != std::string::npos)
        {
            const std::string lang = member.substr(13, member.find('/', 13) - 13);
            for (const Word& w : kWords)
                if (lang == w.table)
                    changed |= PatchTable(data, w.marketplace, w.quit);
        }
        return changed || customRace;
    }
    if (zip.rfind("media/stringtables/", 0) == 0 && zip.size() > 23 && zip.compare(zip.size() - 4, 4, ".zip") == 0)
        return PcWording(data, zip.substr(19, zip.size() - 23), member) || customRace;
    if (zip == "media/ui.zip" && member == "flows/forza.xml")
        return PatchForzaFlow(data);
    if (RaceNowNoCountdown() && (member == "flows/exhibitioncircuitrace.xml" || member == "ui/flows/exhibitioncircuitrace.xml"))
        return PatchRaceFlowCountdown(data);
    return customRace;
}

// ---- mods ------------------------------------------------------------------------------------------------

struct ModFile
{
    std::string member; // as it goes in the zip ('/', the mod's own case)
    fs::path file;
};

// The mods' files for one zip, in apply order (mods by name; a later mod wins).
std::vector<ModFile> ModFiles(const std::string& zip)
{
    std::vector<ModFile> files;
    std::error_code ec;
    // Enabled DLC packs' Media\DLCZips\overlay folders first (a mod package carrying its flows, such as Roguelike
    // Career: switched with the package), then the mods folder.
    std::vector<fs::path> packs;
    for (const auto& pack : fs::directory_iterator(DlcDir(), ec))
        if (pack.is_directory(ec))
            if (const fs::path o = DlcPackageRoot(pack.path()) / "Media" / "DLCZips" / "overlay"; fs::is_directory(o, ec))
                packs.push_back(o);
    std::sort(packs.begin(), packs.end());
    std::vector<fs::path> dirs = packs, mine;
    const fs::path mods = UserDir() / "mods";
    if (fs::is_directory(mods, ec))
        for (const auto& e : fs::directory_iterator(mods, ec))
            if (e.is_directory(ec) && e.path().filename().string()[0] != '_' && e.path().filename().string()[0] != '.')
                mine.push_back(e.path());
    std::sort(mine.begin(), mine.end());
    dirs.insert(dirs.end(), mine.begin(), mine.end());
    for (const fs::path& dir : dirs)
    {
        // The zip's folder inside the mod, matched case-insensitively: <mod>\game\media\ui.zip\...
        for (const auto& e : fs::recursive_directory_iterator(dir, ec))
        {
            if (!e.is_regular_file(ec))
                continue;
            const std::string rel = fs::relative(e.path(), dir, ec).generic_string();
            const std::string lrel = Lower(rel);
            for (const char* root : { "game/", "update/" })
                if (lrel.rfind(root + zip + "/", 0) == 0)
                    files.push_back({ rel.substr(strlen(root) + zip.size() + 1), e.path() });
        }
    }
    return files;
}

// ---- DLC names and thumbnails for a mod that has the DLC cars ---------------------------------------------
//
// With such a mod (Forza Plus 2) the DLC packs are hidden (XamContentCreateEnumerator): the mod's database
// lists their cars already. The cars' names and dealership thumbnails were only ever in the packs, though:
// each pack's <n>Overrides1_pri_<p>.zip has every language's Data_Car.str (the highest priority one is the
// newest), and its other zips media/UI/Textures/Thumbnails/*. They go into the game's string table and
// texture zips, extracted once to Documentsm2\cache\dlc-names.
std::vector<ModFile> DlcFiles(const std::string& zip)
{
    static const std::map<std::string, std::vector<ModFile>> byZip = [] {
        std::map<std::string, std::vector<ModFile>> out;
        if (!VfsModsCarryDlc())
            return out;
        std::error_code ec;
        const fs::path cache = UserDir() / "cache" / "dlc-names";
        std::map<std::string, std::pair<int, fs::path>> names; // language -> (priority, pack zip)
        std::vector<fs::path> zips;
        for (const auto& pack : fs::directory_iterator(DlcDir(), ec))
            if (pack.is_directory(ec))
                for (const auto& z : fs::directory_iterator(DlcPackageRoot(pack.path()) / "Media" / "DLCZips", ec))
                    if (z.path().extension() == ".zip")
                        zips.push_back(z.path());
        auto extract = [&](const std::string& target, const std::string& member, const std::vector<uint8_t>& data) {
            fs::path file = cache / target / member;
            file.make_preferred();
            if (fs::file_size(file, ec) != data.size())
            {
                fs::create_directories(file.parent_path(), ec);
                std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
            }
            out[target].push_back({ member, file });
        };
        for (const fs::path& z : zips)
        {
            const std::string stem = Lower(z.stem().string());
            const size_t pri = stem.find("_pri_");
            std::ifstream in(z, std::ios::binary);
            const std::vector<uint8_t> bytes{ std::istreambuf_iterator<char>(in), {} };
            if (stem.find("overrides") != std::string::npos && pri != std::string::npos)
            {
                const int priority = atoi(stem.c_str() + pri + 5);
                ForEachZipMember(bytes, "data_car.str", [&](const std::string& n, const std::vector<uint8_t>&) {
                    const std::string lang = Lower(n.substr(0, n.find('/')));
                    if (!names.count(lang) || names[lang].first < priority)
                        names[lang] = { priority, z };
                });
            }
            else
                ForEachZipMember(bytes, "media/ui/textures/thumbnails/", [&](const std::string& n, const std::vector<uint8_t>& d) {
                    extract("media/ui/textures.zip", "Thumbnails/" + n.substr(n.rfind('/') + 1), d);
                });
        }
        for (const auto& [lang, best] : names)
        {
            std::vector<uint8_t> data;
            if (ReadZipMember(best.second, lang + "/Data_Car.str", data))
                extract("media/stringtables/" + lang + ".zip", "Data_Car.str", data);
        }
        size_t count = 0;
        for (const auto& [_, files] : out)
            count += files.size();
        Log("overlay: %zu DLC names and thumbnails from the packs, for the mod", count);
        return out;
    }();
    auto it = byZip.find(zip);
    return it == byZip.end() ? std::vector<ModFile>{} : it->second;
}

// ---- zip rewriting ---------------------------------------------------------------------------------------

uint32_t Crc32(const uint8_t* p, size_t n)
{
    static uint32_t table[256] = {};
    if (!table[1])
        for (uint32_t i = 0; i < 256; i++)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    uint32_t c = ~0u;
    for (size_t i = 0; i < n; i++)
        c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return ~c;
}

uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24); }
void Put16(std::vector<uint8_t>& o, uint32_t v) { o.push_back(uint8_t(v)), o.push_back(uint8_t(v >> 8)); }
void Put32(std::vector<uint8_t>& o, uint32_t v) { Put16(o, v & 0xFFFF), Put16(o, v >> 16); }

struct Writer
{
    std::vector<uint8_t> out, central;
    uint32_t count = 0;
    void Add(const std::string& name, uint16_t method, uint16_t time, uint16_t date, uint32_t crc, const uint8_t* body, uint32_t csize,
        uint32_t usize)
    {
        const uint32_t offset = uint32_t(out.size());
        Put32(out, 0x04034B50), Put16(out, 20), Put16(out, 0), Put16(out, method), Put16(out, time), Put16(out, date);
        Put32(out, crc), Put32(out, csize), Put32(out, usize), Put16(out, uint32_t(name.size())), Put16(out, 0);
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), body, body + csize);
        Put32(central, 0x02014B50), Put16(central, 20), Put16(central, 20), Put16(central, 0), Put16(central, method);
        Put16(central, time), Put16(central, date), Put32(central, crc), Put32(central, csize), Put32(central, usize);
        Put16(central, uint32_t(name.size())), Put16(central, 0), Put16(central, 0), Put16(central, 0), Put16(central, 0);
        Put32(central, 0), Put32(central, offset);
        central.insert(central.end(), name.begin(), name.end());
        count++;
    }
    void Stored(const std::string& name, const std::vector<uint8_t>& data)
    {
        Add(name, 0, 0, 0x21, Crc32(data.data(), data.size()), data.data(), uint32_t(data.size()), uint32_t(data.size()));
    }
    std::vector<uint8_t> Finish()
    {
        const uint32_t cdStart = uint32_t(out.size());
        out.insert(out.end(), central.begin(), central.end());
        Put32(out, 0x06054B50), Put16(out, 0), Put16(out, 0), Put16(out, count), Put16(out, count);
        Put32(out, uint32_t(central.size())), Put32(out, cdStart), Put16(out, 0);
        return std::move(out);
    }
};

// The zip with its members changed (built in, then mods). `changed` counts the members that differ.
bool Rewrite(const std::string& zipName, const std::vector<uint8_t>& zip, const std::vector<ModFile>& mods, std::vector<uint8_t>& result,
    int& changed)
{
    changed = 0;
    if (zip.size() < 22)
        return false;
    size_t eocd = zip.size() - 22;
    while (eocd > 0 && U32(&zip[eocd]) != 0x06054B50)
        eocd--;
    if (U32(&zip[eocd]) != 0x06054B50)
        return false;
    std::map<std::string, const ModFile*> modByMember; // the last mod wins
    for (const ModFile& m : mods)
        modByMember[Lower(m.member)] = &m;
    // Members to inflate and change: by name, from one pass over the archive.
    std::map<std::string, std::vector<uint8_t>> inflated;
    std::vector<uint8_t> graphicsScene;
    std::vector<CustomRaceFile> added;
    ForEachZipMember(zip, "", [&](const std::string& n, const std::vector<uint8_t>& d) {
        std::vector<uint8_t> copy = d;
        const std::string l = Lower(n);
        if (zipName == "media/ui.zip" && l == "scenes/p_scenes/p_opt/p_opt_hudoptions.xgf")
            graphicsScene = d;
        const bool builtIn = BuiltIn(zipName, l, copy);
        if (CustomRaceFile file = CustomRaceAdded(zipName, l, copy); !file.member.empty())
            added.push_back(std::move(file));
        if (modByMember.count(l) || builtIn)
            inflated.emplace(l, std::move(copy));
    });
    const uint32_t count = U16(&zip[eocd + 10]), cdOffset = U32(&zip[eocd + 16]);
    Writer w;
    size_t p = cdOffset;
    for (uint32_t e = 0; e < count; e++)
    {
        if (p + 46 > zip.size() || U32(&zip[p]) != 0x02014B50)
            return false;
        const uint16_t method = U16(&zip[p + 10]), time = U16(&zip[p + 12]), date = U16(&zip[p + 14]);
        const uint32_t crc = U32(&zip[p + 16]), csize = U32(&zip[p + 20]), usize = U32(&zip[p + 24]);
        const uint16_t nameLen = U16(&zip[p + 28]), extraLen = U16(&zip[p + 30]), commentLen = U16(&zip[p + 32]);
        const uint32_t local = U32(&zip[p + 42]);
        const std::string name(reinterpret_cast<const char*>(&zip[p + 46]), nameLen);
        p += 46 + nameLen + extraLen + commentLen;
        if (local + 30 > zip.size() || U32(&zip[local]) != 0x04034B50)
            return false;
        const size_t data = local + 30 + U16(&zip[local + 26]) + U16(&zip[local + 28]);
        if (data + csize > zip.size())
            return false;
        const std::string l = Lower(name);
        if (auto mod = modByMember.find(l); mod != modByMember.end())
        {
            std::ifstream in(mod->second->file, std::ios::binary);
            w.Stored(name, std::vector<uint8_t>{ std::istreambuf_iterator<char>(in), {} });
            modByMember.erase(mod);
            changed++;
        }
        else if (auto it = inflated.find(l); it != inflated.end())
        {
            w.Stored(name, it->second);
            changed++;
        }
        else
            w.Add(name, method, time, date, crc, &zip[data], csize, usize);
    }
    if (!graphicsScene.empty() && MakeGraphicsScene(graphicsScene))
    {
        w.Stored(kGraphicsScene, graphicsScene);
        w.Stored(kGraphicsBehavior, std::vector<uint8_t>(kGraphicsBehaviorLua, kGraphicsBehaviorLua + sizeof(kGraphicsBehaviorLua) - 1));
        changed += 2;
    }
    if (std::vector<uint8_t> icon; zipName == "media.zip" && MakeGraphicsIcon(icon))
    {
        w.Stored(kGraphicsIcon, icon);
        changed++;
    }
    if (RaceNowOn() && zipName == "media/ui.zip") // --racenow's boot flow
    {
        const std::string flow = RaceNowFlow();
        w.Stored("Flows/RaceNow.xml", std::vector<uint8_t>(flow.begin(), flow.end()));
        changed++;
    }
    for (const CustomRaceFile& file : added)
        if (!modByMember.count(Lower(file.member)))
        {
            w.Stored(file.member, file.data);
            changed++;
        }
    for (const auto& [l, m] : modByMember) // new files from mods
    {
        std::ifstream in(m->file, std::ios::binary);
        w.Stored(m->member, std::vector<uint8_t>{ std::istreambuf_iterator<char>(in), {} });
        changed++;
    }
    result = w.Finish();
    return true;
}

// What the overlay depends on: the zip, the mods' files, and this code's version.
std::string Stamp(const fs::path& zip, const std::vector<ModFile>& mods)
{
    std::error_code ec;
    std::string s = "overlay 20 " + std::to_string(fs::file_size(zip, ec)) + " " + std::to_string(fs::last_write_time(zip, ec).time_since_epoch().count()) +
                    " exhaust " + std::to_string(ExhaustScale()) + " words " + std::to_string(kPcWordingHash) + " custom race " + std::to_string(GetSettings().customRace);
    for (const ModFile& m : mods)
        s += "\n" + m.file.string() + " " + std::to_string(fs::file_size(m.file, ec)) + " " + std::to_string(fs::last_write_time(m.file, ec).time_since_epoch().count());
    return s;
}
}

// The zip the game should open for `host` (a zip under the game or update folder): `host` itself, or a
// patched copy. `zip` is its path under that folder, lowercase with '/' ("media/ui.zip").
fs::path ZipOverlay(const std::string& zip, const fs::path& host)
{
    static std::mutex mutex;
    static std::map<std::string, fs::path> done;
    static const bool off = getenv("FM2_NO_OVERLAY") != nullptr;
    if (off)
        return host;
    std::lock_guard lock(mutex);
    const float exhaust = ExhaustScale();
    // the exhaust's scale can change while the game runs (the audio options): a zip opened again then is built again
    const std::string key = Lower(host.string()) + " " + std::to_string(exhaust);
    if (auto it = done.find(key); it != done.end())
        return it->second;
    fs::path result = host;
    std::vector<ModFile> mods = DlcFiles(zip);
    for (ModFile& m : ModFiles(zip)) // the mods' own files win
        mods.push_back(std::move(m));
    const bool builtIn = zip == "media/ui.zip" || zip == "media.zip" || zip.rfind("media/stringtables/", 0) == 0 || (zip == kHarmonicZip && exhaust != 1.0f);
    if (builtIn || !mods.empty())
    {
        std::error_code ec;
        const fs::path dir = UserDir() / "cache" / "overlay";
        std::string flat = Lower(host.parent_path().filename().string() + "_" + zip);
        std::replace(flat.begin(), flat.end(), '/', '_');
        if (zip == kHarmonicZip) // one copy per scale: the game may still have another open
            flat += "_" + std::to_string(int(exhaust * 100)) + ".zip";
        else if (RaceNowOn()) // its own copy: a normal start keeps the countdown
            flat += "_racenow.zip";
        const fs::path patched = dir / flat, stampFile = dir / (flat + ".stamp");
        const std::string want = Stamp(host, mods);
        std::string have;
        {
            std::ifstream in(stampFile, std::ios::binary);
            have.assign(std::istreambuf_iterator<char>(in), {});
        }
        if (have == want && fs::exists(patched, ec) && !RaceNowOn()) // a --racenow copy holds its payload
            result = patched;
        else
        {
            std::ifstream in(host, std::ios::binary);
            const std::vector<uint8_t> original{ std::istreambuf_iterator<char>(in), {} };
            std::vector<uint8_t> out;
            int changed = 0;
            if (Rewrite(zip, original, mods, out, changed) && changed)
            {
                fs::create_directories(dir, ec);
                std::ofstream(patched, std::ios::binary).write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
                std::ofstream(stampFile, std::ios::binary) << want;
                result = patched;
                Log("overlay: %s: %d members changed (%zu mod files), %s", host.string().c_str(), changed, mods.size(), patched.string().c_str());
            }
        }
    }
    done[key] = result;
    return result;
}
