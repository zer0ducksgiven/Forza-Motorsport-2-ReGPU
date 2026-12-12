// Custom Race: the fourth option of the Arcade menu. A race against AI drivers with the rules of the online
// lobby (track, laps, damage, tyre wear and fuel, car restrictions, a series), the car of each AI driver chosen from
// the Arcade cars or the player's own garage.
//
// The game has all of that in its LAN lobby, which runs with one player. Custom Race opens that lobby from the Arcade
// menu (Flows/CustomRace.xml, made below from Multiplayer.xml) and marks it with UI.Storage.CustomRace in Lua and
// CustomRaceOn() here; the changes below apply to a marked lobby only, so LAN and online games stay as they are:
//   - no traffic to or from other PCs (kernel/net.cpp asks CustomRaceOn())
//   - pausing stops the race, as in the other Arcade modes
//   - the AI drivers' car choice lists the garage, and the lobby keeps such a car when its options change
//   - no "you are launching the race by yourself" question
#include "hooks/custom_race.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <map>

#include "kernel/imports.h"
#include "kernel/runtime.h"
#include "log.h"
#include "settings.h"

namespace
{
std::atomic<bool> g_on{ false };
thread_local bool t_checkingAiCars = false;

// ---- text ------------------------------------------------------------------------------------------------

struct Text
{
    const char* lang; // the string table folder's name, lowercase
    const char16_t* title;
    const char16_t* description;
    const char16_t* start;       // the lobby's A button
    const char16_t* exit;        // its B button
    const char16_t* confirmExit;
};
const Text kText[] = {
    { "en", u"Custom Race", u"Set up your own race: choose the track, the laps and the rules, and the car each AI driver takes, from your garage too.",
        u"Start Race", u"Leave", u"Are you sure you want to leave this race?" },
    { "de", u"Eigenes Rennen", u"Stellen Sie Ihr eigenes Rennen zusammen: Strecke, Runden, Regeln und das Auto jedes KI-Fahrers, auch aus Ihrer Garage.",
        u"Rennen starten", u"Verlassen", u"Möchten Sie dieses Rennen wirklich verlassen?" },
    { "fr", u"Course personnalisée", u"Créez votre propre course : choisissez le circuit, les tours, les règles et la voiture de chaque pilote IA, même dans votre garage.",
        u"Lancer la course", u"Quitter", u"Voulez-vous vraiment quitter cette course ?" },
    { "es", u"Carrera personalizada", u"Crea tu propia carrera: elige el circuito, las vueltas, las reglas y el coche de cada piloto de la IA, también de tu garaje.",
        u"Iniciar carrera", u"Salir", u"¿Seguro que quieres salir de esta carrera?" },
    { "it", u"Gara personalizzata", u"Crea la tua gara: scegli il tracciato, i giri, le regole e l'auto di ogni pilota IA, anche dal tuo garage.",
        u"Avvia gara", u"Esci", u"Sei sicuro di voler uscire da questa gara?" },
    { "pl", u"Własny wyścig", u"Przygotuj własny wyścig: wybierz tor, liczbę okrążeń, zasady i samochód każdego kierowcy SI, także ze swojego garażu.",
        u"Rozpocznij wyścig", u"Wyjdź", u"Czy na pewno chcesz opuścić ten wyścig?" },
    { "cz", u"Vlastní závod", u"Připravte si vlastní závod: zvolte trať, počet kol, pravidla a vůz každého jezdce AI, třeba i ze své garáže.",
        u"Spustit závod", u"Odejít", u"Opravdu chcete odejít z tohoto závodu?" },
    { "hu", u"Egyéni verseny", u"Állítsd össze a saját versenyedet: válaszd ki a pályát, a körök számát, a szabályokat és az MI-versenyzők autóit, akár a saját garázsodból.",
        u"Verseny indítása", u"Kilépés", u"Biztosan el szeretnéd hagyni ezt a versenyt?" },
    { "jp", u"カスタムレース", u"コース、周回数、ルール、AIドライバーの車を自由に選んでレースができます。自分のガレージの車も使えます。",
        u"レース開始", u"退出", u"このレースから退出しますか?" },
    { "ko", u"사용자 지정 레이스", u"트랙, 랩 수, 규칙과 각 AI 드라이버의 차량을 직접 선택하십시오. 내 차고의 차량도 사용할 수 있습니다.",
        u"레이스 시작", u"나가기", u"이 레이스에서 나가시겠습니까?" },
    { "chs", u"自定义比赛", u"创建您自己的比赛: 选择赛道、圈数、规则以及每位 AI 车手的赛车，也可以使用您车库中的赛车。", u"开始比赛", u"离开", u"您确定要离开本场比赛吗?" },
    { "cht", u"自訂比賽", u"建立您自己的比賽: 選擇賽道、圈數、規則以及每位 AI 車手的賽車，也可以使用您車庫中的賽車。", u"開始比賽", u"離開", u"是否確定要離開此比賽?" },
};

const Text& TextFor(const std::string& lang)
{
    for (const Text& t : kText)
        if (lang == t.lang)
            return t;
    return kText[0];
}

// A string table ("LSB2", as launcher/strtable.py reads them): strings by key (A), the symbols' names and order (B),
// a section left as it is (X) and the keys in symbol order (C). Big-endian after the first 12 bytes.
class StringTable
{
public:
    bool Read(const std::vector<uint8_t>& d)
    {
        if (d.size() < 0x24 || memcmp(d.data(), "LSB2", 4) != 0)
            return false;
        const size_t a = U32(d, 0x14), b = U32(d, 0x18), x = U32(d, 0x1C), c = U32(d, 0x20);
        if (!a || !b)
            return false;
        head_.assign(d.begin(), d.begin() + 0x14);
        if (x)
            other_.assign(d.begin() + ptrdiff_t(x), c ? d.begin() + ptrdiff_t(c) : d.end());
        const size_t count = U32(d, a + 4), text = a + 8 + 6 * count + 6;
        for (size_t i = 0; i < count; i++)
        {
            std::u16string& s = strings_[U16(d, a + 8 + 6 * i)];
            for (size_t at = text + 2 * size_t(U32(d, a + 8 + 6 * i + 2)); const uint16_t unit = U16(d, at); at += 2)
                s += char16_t(unit);
        }
        const size_t symbols = U32(d, b + 4), names = b + 8 + 8 * symbols;
        order_.resize(symbols);
        for (size_t i = 0; i < symbols; i++)
        {
            const size_t at = b + 8 + 8 * i, index = U16(d, at + 2);
            if (index < 1 || index > symbols)
                return false;
            Symbol& s = order_[index - 1];
            s.key = U16(d, at);
            for (size_t n = names + U32(d, at + 4); n < d.size() && d[n]; n++)
                s.name += char(d[n]);
        }
        hasOrder_ = c != 0;
        if (c)
            tail_.assign(d.begin() + ptrdiff_t(std::min<size_t>(c + U32(d, c), d.size())), d.end());
        return true;
    }

    // The text of a symbol, added when the table has none of that name.
    void Set(const char* name, const char16_t* text)
    {
        for (const Symbol& s : order_)
            if (s.name == name)
            {
                strings_[s.key] = text;
                return;
            }
        // The game finds a string by this hash of its name (sub_82599F18 at 16 bits, where the first letter drops out).
        uint16_t key = 0xFFFF;
        for (const char* c = name + 1; *c; c++)
        {
            key ^= uint16_t(tolower(*c));
            key = uint16_t(key << 7 | key >> 9);
        }
        strings_[key] = text;
        order_.push_back({ key, name });
    }

    std::vector<uint8_t> Write() const
    {
        std::vector<uint8_t> a, units, b, names, c;
        Put32(a, 0), Put32(a, uint32_t(strings_.size()));
        for (const auto& [key, s] : strings_)
        {
            Put16(a, key), Put32(a, uint32_t(units.size() / 2));
            for (const char16_t unit : s)
                Put16(units, unit);
            Put16(units, 0);
        }
        Put16(a, 0xFFFF), Put32(a, uint32_t(units.size() / 2));
        a.insert(a.end(), units.begin(), units.end());
        Put16(a, 0);
        Size(a);
        std::map<uint16_t, std::pair<uint16_t, uint32_t>> byKey;
        Put32(c, uint32_t(8 + 2 * order_.size())), Put32(c, uint32_t(order_.size()));
        for (size_t i = 0; i < order_.size(); i++)
        {
            byKey[order_[i].key] = { uint16_t(i + 1), uint32_t(names.size()) };
            names.insert(names.end(), order_[i].name.begin(), order_[i].name.end());
            names.push_back(0);
            Put16(c, order_[i].key);
        }
        Put32(b, 0), Put32(b, uint32_t(byKey.size()));
        for (const auto& [key, at] : byKey)
            Put16(b, key), Put16(b, at.first), Put32(b, at.second);
        b.insert(b.end(), names.begin(), names.end());
        Size(b);
        std::vector<uint8_t> out = head_;
        const uint32_t bAt = uint32_t(0x24 + a.size()), xAt = uint32_t(bAt + b.size()), cAt = uint32_t(xAt + other_.size());
        Put32(out, 0x24), Put32(out, bAt), Put32(out, other_.empty() ? 0 : xAt), Put32(out, hasOrder_ ? cAt : 0);
        out.insert(out.end(), a.begin(), a.end());
        out.insert(out.end(), b.begin(), b.end());
        out.insert(out.end(), other_.begin(), other_.end());
        if (hasOrder_)
            out.insert(out.end(), c.begin(), c.end());
        out.insert(out.end(), tail_.begin(), tail_.end());
        return out;
    }

private:
    struct Symbol
    {
        uint16_t key = 0;
        std::string name;
    };

    static uint16_t U16(const std::vector<uint8_t>& d, size_t at) { return at + 2 <= d.size() ? uint16_t(d[at] << 8 | d[at + 1]) : uint16_t(0); }
    static uint32_t U32(const std::vector<uint8_t>& d, size_t at) { return uint32_t(U16(d, at)) << 16 | U16(d, at + 2); }
    static void Put16(std::vector<uint8_t>& d, uint32_t v) { d.push_back(uint8_t(v >> 8)), d.push_back(uint8_t(v)); }
    static void Put32(std::vector<uint8_t>& d, uint32_t v) { Put16(d, v >> 16 & 0xFFFF), Put16(d, v & 0xFFFF); }
    static void Size(std::vector<uint8_t>& section)
    {
        std::vector<uint8_t> size;
        Put32(size, uint32_t(section.size()));
        std::copy(size.begin(), size.end(), section.begin());
    }

    std::vector<uint8_t> head_, other_, tail_;
    std::map<uint16_t, std::u16string> strings_;
    std::vector<Symbol> order_;
    bool hasOrder_ = false;
};

// The language folder and file name of a string table, lowercase: the disc has a zip per language, the title update
// one folder per language in its media.zip.
bool TableName(const std::string& zip, const std::string& member, std::string& lang, std::string& file)
{
    if (zip.rfind("media/stringtables/", 0) == 0 && zip.size() > 23)
    {
        lang = zip.substr(19, zip.size() - 23);
        file = member;
        return true;
    }
    const size_t slash = member.rfind("stringtables/", 0) == 0 ? member.find('/', 13) : std::string::npos;
    if (zip != "media.zip" || slash == std::string::npos)
        return false;
    lang = member.substr(13, slash - 13);
    file = member.substr(slash + 1);
    return true;
}

// ---- flows -----------------------------------------------------------------------------------------------

// Edits to one flow: applied together, or not at all when a line of it isn't as expected.
class Flow
{
public:
    Flow(const char* name, const std::vector<uint8_t>& data) : name_(name)
    {
        for (const uint8_t c : data) // without the CRs, for the anchors of more than one line
            if (c != '\r')
                text_ += char(c);
    }

    // `before` and `after` around the first `anchor` from `from` on.
    void Around(const std::string& anchor, const std::string& before, const std::string& after, size_t from = 0)
    {
        const size_t at = text_.find(anchor, from);
        if (at == std::string::npos)
        {
            Log("overlay: custom race: %s has no \"%s\"", name_, anchor.c_str());
            good_ = false;
            return;
        }
        text_.insert(at + anchor.size(), after);
        text_.insert(at, before);
    }
    void Before(const std::string& anchor, const std::string& text, size_t from = 0) { Around(anchor, text, "", from); }
    void After(const std::string& anchor, const std::string& text, size_t from = 0) { Around(anchor, "", text, from); }
    void Replace(const std::string& anchor, const std::string& text, size_t from = 0)
    {
        const size_t at = text_.find(anchor, from);
        if (at == std::string::npos)
            Before(anchor, ""); // says so
        else
            text_.replace(at, anchor.size(), text);
    }
    size_t Find(const std::string& what) const { return std::min(text_.find(what), text_.size()); }
    const std::string& Get() const { return text_; }

    bool Put(std::vector<uint8_t>& data) const
    {
        if (good_)
            data.assign(text_.begin(), text_.end());
        return good_;
    }

private:
    const char* name_;
    std::string text_;
    bool good_ = true;
};

// A flow declares the strings it uses; their text comes from its string table (CustomRacePatch).
std::string StringIds(std::initializer_list<const char*> ids)
{
    std::string s;
    for (const char* id : ids)
        s += std::string("\n        <string id=\"") + id + "\" text=\"\"/>";
    return s;
}

bool PatchArcadeMenu(std::vector<uint8_t>& data)
{
    Flow f("ArcadeMenu.xml", data);
    f.After("<strings>", StringIds({ "IDS_CustomRace", "IDS_DESC_CustomRace" }));
    f.Before("<!-- Time Trial -->", R"xml(<!-- Custom Race -->
            <flow path="GAME:\Media\UI\Flows\CustomRace.xml"/>

            )xml");
    f.Before("BoundChoice = \"UI.Flow.ArcadeMode\"", R"lua(Menu[4] = {Text="[UI.Strings.IDS_CustomRace]",	Desc="[UI.Strings.IDS_DESC_CustomRace]", Event="CustomRace",	VideoPath="GAME:\\Media\\UI\\Videos\\A_PRE\\A_PRE_MenuOption1.bik", OptionID=4}
		UI.Storage.CustomRace = nil
		pcall(error, "FM2CUSTOM off")

        )lua");
    f.Before("<choice event=\"Exhibition\">", R"xml(<choice event="CustomRace">
			<logic>
			    UI:fireControlEvent("AcceptContinue")
                UI.Flow.Mode = "CustomRace"
			</logic>
			<flow path="GAME:\Media\UI\Flows\CustomRace.xml"/>
		</choice>
		)xml");
    return f.Put(data);
}

// Flows/CustomRace.xml: Multiplayer.xml's packages, strings and constants, then the LAN lobby's setup screen.
std::vector<uint8_t> CustomRaceFlow(const std::vector<uint8_t>& multiplayer)
{
    const std::string m(multiplayer.begin(), multiplayer.end());
    auto part = [&](const char* from, const char* to) {
        const size_t a = m.find(from), b = a == std::string::npos ? a : m.find(to, a);
        return b == std::string::npos ? std::string() : m.substr(a, b + strlen(to) - a);
    };
    const std::string resource = part("<resource>", "</resource>"), strings = part("<strings>", "</strings>"),
                      constants = part("UI.Flow.Power200", "TrackLength7km = 7000");
    if (resource.empty() || strings.empty() || constants.empty())
    {
        Log("overlay: custom race: Multiplayer.xml isn't as expected: no Custom Race");
        return {};
    }
    const std::string f = "<flow>\n    " + resource + "\n    " + strings + R"xml(
    <logic>
        )xml" + constants + R"xml(

        UI.Storage.CustomRace = true
        pcall(error, "FM2CUSTOM on")
        UI.Flow.InLobby = false
        UI.Flow.GamePath = "Live"
        UI.Flow.LiveGamePath = "Live"
        UI.Flow.AssistPropBag = "Arcade"
        Lobby.gameOptions:InitSinglePlayerDefaults()
        Lobby:SetSystemLink()
    </logic>
    <setloadedpackage name="live_creatematch" reversename="ArcadeMainMenu"/>
    <flow path="GAME:\Media\UI\Flows\CreateMatch.xml" keephistory="false"/>
    <logic>
        Lobby:ExitLobby()
        Lobby.gameOptions:InitSinglePlayerDefaults()
        UI.Flow.GamePath = "Arcade"
    </logic>
</flow>
)xml";
    return { f.begin(), f.end() };
}

// The lobby's size means nothing here: its row goes (with a race for one, 8 places are 7 AI drivers and the player).
const char kNoMaxPlayers[] = R"lua(
			if UI.Storage.CustomRace then
				Lobby.gameOptions.MaxPlayers = 8
				for tab = 1, table.getn(TabsTable) do
					local options = TabsTable[tab].Options
					for i = table.getn(options), 1, -1 do
						if options[i].Token == "MaxPlayers" then
							table.remove( options, i )
						end
					end
				end
			end
)lua";
const char kOptionsFile[] = R"(dofile('GAME:\\media\\UI\\behaviors\\Network\\TabbedMPOptionFlowFunc.lua'))";


// The garage cars the car restrictions allow, as LiveClassSelect.xml has them for the player.
const char kGarageClause[] = R"lua(
			UI.Flow.restrictionClause = DB:getMPCarRestrictionsClause()
			if Lobby.gameOptions.CarClassGame == Lobby.E_OPTION_VALUE_ANY then
				UI.Flow.careerRestrictionClause = " WHERE 1=1" .. UI.Flow.restrictionClause
			elseif Lobby.gameOptions.CarClassGame == Lobby.E_OPTION_VALUE_NO_RACE_CARS then
				UI.Flow.careerRestrictionClause = " WHERE Garage.ClassID&lt;6 " .. UI.Flow.restrictionClause
			else
				UI.Flow.careerRestrictionClause = " WHERE Garage.ClassID=" .. Lobby.gameOptions.CarClassGame .. UI.Flow.restrictionClause
			end
)lua";

// An AI driver's garage car that the (changed) car restrictions rule out: the first Arcade car they allow instead.
// The query for stock cars has the models as Garage and the garage itself as CareerGarage.
const char kCheckGarageCars[] = R"lua(
			local upgraded = Lobby.gameOptions.ForceStockUpgradesAndTuning ~= 1
			local idColumn = upgraded and "Garage.Id" or "CareerGarage.Id"
			local drivers = DB:execute("SELECT Id FROM AIPlayers")
			for i = 1, drivers.recordCount do
				local driver = Lobby:getPlayerByAIID( drivers:getValue(i, "Id", false) )
				local car = driver and driver.garageId
				if car and car &gt; 0 and DB:mpCarQuery( Lobby.activePlayer.DB.Garage, UI.Flow.careerRestrictionClause .. " AND " .. idColumn .. "=" .. car, upgraded ).recordCount == 0 then
					local cars = Lobby.activePlayer.garage:GetArcadeCarList("", UI.Flow.careerRestrictionClause .. " ORDER BY ClassID, PerformanceIndex")
					if cars.recordCount &gt; 0 then
						driver.stockModelId = cars:getValue(1, "Id", false)
						driver.carColor = 0
						driver:OnCarSelect()
					end
				end
			end
)lua";

bool PatchLobby(std::vector<uint8_t>& data)
{
    Flow f("Lobby.xml", data);
    f.After("<strings>", StringIds({ "IDS_CustomRace", "IDS_CustomRaceStart", "IDS_CustomRaceExit", "IDS_CustomRaceConfirmExit" }));
    f.Before("if not Initialized then", std::string("if UI.Storage.CustomRace then") + kGarageClause + kCheckGarageCars + "\t\tend\n        ");
    f.After("UI.Flow.SceneTitle = \"[UI.Strings.IDS_Lobby]\"", R"lua(
            if UI.Storage.CustomRace then
                UI.Flow.SceneTitle = "[UI.Strings.IDS_CustomRace]"
            end)lua");
    f.After("L_Thumb = \"{colour='255 255 255 255'}[UI.StringTables.loadnewprofile_Flow.IDS_Player_Feedback]\",\n            }", R"lua(
            if UI.Storage.CustomRace then
                HelpButtonTexts.A = "{colour='255 255 255 255'}[UI.Strings.IDS_CustomRaceStart]"
                HelpButtonTexts.B = "{colour='255 255 255 255'}[UI.Strings.IDS_CustomRaceExit]"
                HelpButtonTexts.L_Thumb = nil
                for i = table.getn(Options), 1, -1 do
                    if Options[i].Token == "MaxPlayers" then
                        table.remove( Options, i )
                    end
                end
            end)lua");
    const size_t exit = f.Find("<choice event=\"LobbyExit\">");
    f.After("PopupMessage = \"[UI.Strings.IDS_ConfirmExit]\"", R"lua(
                if UI.Storage.CustomRace then
                    PopupTitle = "[UI.Strings.IDS_CustomRaceExit]"
                    PopupMessage = "[UI.Strings.IDS_CustomRaceConfirmExit]"
                end)lua", exit);
    f.After("<choice event=\"NoOtherHumans\">", R"xml(
            <logic>
                if UI.Storage.CustomRace then
                    UI:setEvent("CustomRaceLaunch")
                end
            </logic>
            <branch>
                <choice event="CustomRaceLaunch">
                    <logic>
                        Lobby:PrepareForLaunch()
                    </logic>
                    <GoToStart/>
                </choice>
            </branch>)xml");
    return f.Put(data);
}

bool PatchOptions(const char* name, std::vector<uint8_t>& data)
{
    Flow f(name, data);
    f.After(kOptionsFile, kNoMaxPlayers);
    return f.Put(data);
}

// Flows/AI_ClassSelect.xml: the garage as a class, as LiveClassSelect.xml has it for the player.
bool PatchAiClass(std::vector<uint8_t>& data)
{
    Flow f("AI_ClassSelect.xml", data);
    f.Before("if UI.Flow.allowClassSelection then\n\t\t\tUI:setEvent(\"ClassSelect\")", std::string("UI.Flow.careerCarCount = 0\n\t\tif UI.Storage.CustomRace and Lobby.activePlayer.garage.numCars ~= 0 then") +
        kGarageClause + R"lua(			UI.Flow.careerCarCount = DB:mpCarQuery( Lobby.activePlayer.DB.Garage, UI.Flow.careerRestrictionClause, Lobby.gameOptions.ForceStockUpgradesAndTuning ~= 1 ).recordCount
			if UI.Flow.careerCarCount &gt; 0 then
				UI.Flow.allowClassSelection = true
				UI.Flow.allowCarSelection = true
			end
		end
		)lua");
    f.Before("-- Mini-Leaderboard data", R"lua(if UI.Flow.careerCarCount &gt; 0 then
					table.insert( CarClassesTable.Source, 1,
						{
							Id = Lobby.E_GARAGE_CAR_PSEUDOCLASS,
							Name = UI.Strings.IDS_CareerGarage,
							DisplayName = UI.Strings.IDS_CareerGarage,
							Description = UI.Strings.IDS_CareerGarageDesc,
							IconPath = "GAME:\\Media\\UI\\Textures\\A_Map\\A_CLS_ClassSelect\\A_CLS_Cat01-Garage.tga",
							CarImagePath = "GAME:\\Media\\UI\\Textures\\A_Map\\A_CLS_ClassSelect\\Large_Car_Images\\Garage.tga",
							CarSmallImagePath = "GAME:\\Media\\UI\\Textures\\A_Map\\A_CLS_ClassSelect\\Small_Car_Images\\Garage.tga",
							ClassColor = 0,
							MaxPerformanceIndex = 1.0
						} )
				end

				)lua");
    return f.Put(data);
}

// Flows/AI_CarSelect.xml: the garage's own car select for an AI driver, as LiveCarSelect.xml has it for the player (the
// Arcade one shows a garage car without its paint).
const char kAiGarageSelect[] = R"xml(
	<branch>
	<choice event="AiGarage" keephistory="true">
		<flow>
			<scene path="GAME:\Media\UI\Scenes\C_Scenes\C_CAR_CarSelect.xgf">
				UI.Flow.EnableCarList = true
				UI.Flow.DisableHomeIcon = true
				IsGarage = true
				UI.Flow.SceneTitle = "[UI.Strings.IDS_Car_Select]"
				Title = "[UI.Flow.SceneTitle]"
				if UI.Flow.ResetCarSelect or carList == nil then
					carList = Lobby.activePlayer.garage:GetCareerCarList( UI.Flow.careerRestrictionClause .. " ORDER BY " .. tostring(UI.Flow.SortByField or UI.Flow.aiGarageOrder) )
					NavBarStopPoints = {}
					NavBarStopPoints[1] = 0
					NavBarStopPoints[2] = carList:GetLastUnlockedCarIndex()
					Scene:fireUIContractEvent( UI.ResetEventName )
					UI.Flow.ResetCarSelect = false
				end
				CarsTable =
				{
					Source = carList,
					BoundChoice = "UI.Flow.selectedCar",
					BoundField = "Id"
				}
				HelpButtonTexts =
				{
					A = "{colour='0 0 0 255'}[UI.Strings.IDS_Select]",
					B = "{colour='0 0 0 255'}[UI.Strings.IDS_Back]",
					X = "{colour='0 0 0 255'}[UI.Strings.IDS_CAR_LIST_TITLE]",
					Y = "{colour='0 0 0 255'}[UI.Strings.IDS_Toggle]",
				}
			</scene>
			<branch>
				<choice event="CarList">
					<popup path="GAME:\Media\UI\Scenes\C_Scenes\C_MYC_Carlist_Rows.xgf">
						carsTable = Lobby.activePlayer.garage:GetCareerCarList( UI.Flow.careerRestrictionClause .. " ORDER BY " .. tostring(UI.Flow.SortByField or UI.Flow.aiGarageOrder) )
						CarsTable =
						{
							Source = carsTable,
							BoundChoice = "UI.Flow.selectedCar",
							BoundField = "Id",
						}
						SortByTable =
						{
							Source = "SELECT * FROM CarDetails ORDER BY SortOrder",
							BoundChoice = "UI.Flow.SortByField",
							BoundField = "SortField",
						}
						Title = "[UI.Strings.IDS_CAR_LIST_TITLE]"
						HelpButtonTexts =
						{
							A = "{colour='0 0 0 255'}[UI.Strings.IDS_Select]",
							B = "{colour='0 0 0 255'}[UI.Strings.IDS_Back]",
							X = "{colour='0 0 0 255'}[UI.Strings.IDS_CAR_LIST_SORT]",
							Y = "{colour='0 0 0 255'}[UI.Strings.IDS_CAR_LIST_TOP_BOTTOM]",
						}
						function OnSort(sortField)
							carsTable:Refresh( UI.Flow.careerRestrictionClause .. " ORDER BY " .. sortField )
						end
					</popup>
					<logic>
						UI.Flow.ResetCarSelect = true
					</logic>
					<gotostart />
				</choice>
			</branch>
			<logic>
				local selectedPlayer = Lobby:getPlayerByAIID( UI.Flow.aiDriverId )
				selectedPlayer.garageId = UI.Flow.selectedCar
				selectedPlayer:OnCarSelect()
			</logic>
		</flow>
	</choice>

	<choice event="AiArcade" keephistory="true">)xml";

bool PatchAiCar(std::vector<uint8_t>& data)
{
    Flow f("AI_CarSelect.xml", data);
    f.Around("\t</logic>", R"lua(
		if UI.Storage.CustomRace and UI.Flow.SelectedCarClass == Lobby.E_GARAGE_CAR_PSEUDOCLASS then
			UI.Flow.aiGarageOrder = "GarageStatus DESC,Favorite DESC,Garage.ClassID,Garage.PerformanceIndex"
			UI.Flow.ResetCarSelect = true
			UI:setEvent("AiGarage")
		else
			UI:setEvent("AiArcade")
		end
)lua", kAiGarageSelect);
    f.Before("\n</flow>", "\n\t</choice>\n\t</branch>", f.Find("selectedPlayer = nil"));
    return f.Put(data);
}

// Flows/LiveCircuitRace.xml: once every player has finished (the AI drivers don't count), the results left by themselves
// after ten seconds. Here they stay until Continue, and the AI drivers' times come in.
bool PatchResults(std::vector<uint8_t>& data)
{
    Flow f("LiveCircuitRace.xml", data);
    f.Replace("if AllComplete and not alreadyFiredContinue then", "if UI.Storage.CustomRace then\n\t\t\t\tTimeRemainingString = \"\"\n\t\t\telseif AllComplete and not alreadyFiredContinue then");
    return f.Put(data);
}

// Flows/LivePause.xml: an online race goes on under its pause menu; this one stops.
bool PatchPause(std::vector<uint8_t>& data)
{
    Flow f("LivePause.xml", data);
    const std::string unpause = "if UI.Storage.CustomRace then Game:Unpause() end\n\t\t\t\t";
    f.After("<onEnter>", "\n\t\t\tif UI.Storage.CustomRace then Game:Pause() end");
    f.Before("Game:HandleMenuOption(\"Unpause\")", unpause);
    f.Before("Game:HandleMenuOption(\"Quit\")", unpause);
    return f.Put(data);
}
}

bool CustomRaceOn() { return g_on.load(std::memory_order_relaxed); }

bool CustomRaceCommand(const char* text, size_t len)
{
    constexpr char kTag[] = "FM2CUSTOM ";
    if (len < sizeof kTag - 1 || memcmp(text, kTag, sizeof kTag - 1) != 0)
        return false;
    const bool on = std::string(text + sizeof kTag - 1, len - (sizeof kTag - 1)) == "on";
    if (g_on.exchange(on) != on)
        Log("custom race: %s", on ? "on" : "off");
    return true;
}

bool RogueModeOn(); // hooks/roguelike.cpp

// Rogue Mode has the game to itself: Custom Race is off with it.
// Off with Forza Plus 2 too: its race never starts (stuck on the loading screen, or back in the lobby).
bool CustomRaceEnabled()
{
    static const bool forzaPlus = [] {
        std::error_code ec;
        return std::filesystem::is_directory(UserDir() / "mods" / "ForzaPlus2", ec);
    }();
    return GetSettings().customRace && !RogueModeOn() && !forzaPlus;
}

bool CustomRacePatch(const std::string& zip, const std::string& member, std::vector<uint8_t>& data)
{
#if FM2_TITLE_UPDATE
    if (!CustomRaceEnabled()) // off in the launcher: the menus stay as they are
        return false;
    if (zip == "media/ui.zip")
    {
        if (member == "flows/arcademenu.xml")
            return PatchArcadeMenu(data);
        if (member == "flows/creatematch.xml")
            return PatchOptions("CreateMatch.xml", data);
        if (member == "flows/multiplayeroptions.xml")
            return PatchOptions("MultiPlayerOptions.xml", data);
        if (member == "flows/ai_classselect.xml")
            return PatchAiClass(data);
        if (member == "flows/ai_carselect.xml")
            return PatchAiCar(data);
        if (member == "flows/livecircuitrace.xml")
            return PatchResults(data);
        if (member == "flows/livepause.xml")
            return PatchPause(data);
    }
    if (zip == "media.zip" && member == "ui/flows/lobby.xml")
        return PatchLobby(data);
    std::string lang, file;
    if (TableName(zip, member, lang, file) && (file == "arcademenu_flow.str" || file == "lobby_flow.str"))
    {
        StringTable table;
        if (!table.Read(data))
            return false;
        const Text& t = TextFor(lang);
        table.Set("IDS_CustomRace", t.title);
        if (file == "arcademenu_flow.str")
            table.Set("IDS_DESC_CustomRace", t.description);
        else
        {
            table.Set("IDS_CustomRaceStart", t.start);
            table.Set("IDS_CustomRaceExit", t.exit);
            table.Set("IDS_CustomRaceConfirmExit", t.confirmExit);
        }
        data = table.Write();
        return true;
    }
#endif
    return false;
}

CustomRaceFile CustomRaceAdded(const std::string& zip, const std::string& member, const std::vector<uint8_t>& data)
{
#if FM2_TITLE_UPDATE
    if (!CustomRaceEnabled())
        return {};
    if (zip == "media.zip" && member == "ui/flows/multiplayer.xml")
        if (std::vector<uint8_t> flow = CustomRaceFlow(data); !flow.empty())
            return { "UI/Flows/CustomRace.xml", std::move(flow) };
    // The flow's string table: the game looks for one by the flow's name.
    std::string lang, file;
    if (TableName(zip, member, lang, file) && file == "multiplayer_flow.str")
    {
        StringTable table;
        if (!table.Read(data))
            return {};
        const Text& t = TextFor(lang);
        table.Set("IDS_CreateEvent", t.title);
        table.Set("IDS_Exit", t.exit);
        table.Set("IDS_ConfirmExit", t.confirmExit);
        return { member.substr(0, member.size() - file.size()) + "CustomRace_flow.str", table.Write() };
    }
#endif
    return {};
}

#if FM2_TITLE_UPDATE
// Title update addresses, pasted together so tools/xexremap.py leaves them be.
#define TU_SUB(address) sub_##address
#define TU_IMP(address) __imp__sub_##address

PPC_FUNC_IMPL(TU_IMP(82287C18));
PPC_FUNC_IMPL(TU_IMP(82270188));
PPC_FUNC_IMPL(TU_IMP(822881B0));
PPC_EXTERN_FUNC(TU_SUB(8226BB90));

// A lobby player's car choice (r3) becomes garage car r5 of the profile r4, with its upgrades, tuning and paint. An AI
// driver has no profile: the player's, whose garage it is. (+0x48 of a lobby player's vtable: its profile.)
PPC_FUNC(TU_SUB(82287C18))
{
    if (!ctx.r4.u32 && ctx.r3.u32 && CustomRaceOn())
    {
        PPCContext call = ctx;
        TU_SUB(8226BB90)(call, base); // the active player
        if (const uint32_t player = call.r3.u32)
        {
            PPCFunc* getProfile = PPC_LOOKUP_FUNC(base, PPC_LOAD_U32(PPC_LOAD_U32(player) + 0x48));
            getProfile(call, base);
            ctx.r4.u64 = call.r3.u32;
        }
        Log("custom race: an AI driver takes garage car %u", ctx.r5.u32);
        if (!ctx.r4.u32)
            return;
    }
    TU_IMP(82287C18)(ctx, base);
}

// The lobby's check of the AI cars against the car restrictions, after its options change: it sets each one again as a
// stock car, the same model when that still qualifies.
PPC_FUNC(TU_SUB(82270188))
{
    t_checkingAiCars = CustomRaceOn();
    TU_IMP(82270188)(ctx, base);
    t_checkingAiCars = false;
}

// A car choice (r3) becomes the stock model r4. Not during that check for a garage car (+0x19C: its id, or -1): the
// lobby's flow checks those as they are, upgrades included (kCheckGarageCars).
PPC_FUNC(TU_SUB(822881B0))
{
    if (t_checkingAiCars && int32_t(PPC_LOAD_U32(ctx.r3.u32 + 0x19C)) > 0)
        return;
    TU_IMP(822881B0)(ctx, base);
}

PPC_FUNC_IMPL(TU_IMP(8235AA58));

// CNetworkCircuitRaceCoordinator: whether a pause stops the race. Online it doesn't with others in it.
PPC_FUNC(TU_SUB(8235AA58))
{
    TU_IMP(8235AA58)(ctx, base);
    if (CustomRaceOn())
        ctx.r3.u64 = 1;
}

PPC_FUNC_IMPL(TU_IMP(821F9858));

// Whether a car is in the way online (standing, or the wrong way round): it would turn into a ghost.
PPC_FUNC(TU_SUB(821F9858))
{
    TU_IMP(821F9858)(ctx, base);
    if (CustomRaceOn())
        ctx.r3.u64 = 0;
}

PPC_FUNC_IMPL(TU_IMP(8235B9A8));
PPC_FUNC_IMPL(TU_IMP(8235AD80));
PPC_FUNC_IMPL(TU_IMP(823532F0));
PPC_EXTERN_FUNC(TU_SUB(8226BC60));
PPC_EXTERN_FUNC(TU_SUB(825E3488));
PPC_EXTERN_FUNC(TU_SUB(824C9F30));

namespace
{
std::atomic<uint32_t> s_pausedCoordinator; // the race coordinator whose race a pause has stopped, or 0

uint32_t CallVirtual(PPCContext& ctx, uint8_t* base, uint32_t object, uint32_t offset)
{
    PPCContext call = ctx;
    call.r3.u64 = object;
    PPCFunc* method = PPC_LOOKUP_FUNC(base, PPC_LOAD_U32(PPC_LOAD_U32(object) + offset));
    method(call, base);
    return call.r3.u32;
}

// CNetworkCircuitRaceCoordinator's end race timer: +0x168 the milliseconds left (-1: not started), +0x16C the clock's
// time it runs out at. This makes it run out `left` from now.
void SetEndTimer(PPCContext& ctx, uint8_t* base, uint32_t coordinator, uint32_t left)
{
    PPCContext call = ctx;
    TU_SUB(824C9F30)(call, base);
    const uint32_t now = CallVirtual(ctx, base, call.r3.u32, 0);
    PPC_STORE_U32(coordinator + 0x168, left);
    PPC_STORE_U32(coordinator + 0x16C, now + left);
}

bool AiFinished(PPCContext& ctx, uint8_t* base, uint32_t coordinator)
{
    // The drivers: 28 bytes each; +0 the player (vtable +0x50: its session player, +0xC of that its type, 1 = AI), +0xC
    // its progress (vtable +0x18: finished).
    const uint32_t list = CallVirtual(ctx, base, PPC_LOAD_U32(coordinator + 0xC), 0);
    uint32_t drivers = 0;
    for (uint32_t e = PPC_LOAD_U32(list + 4), end = PPC_LOAD_U32(list + 8); e < end; e += 28)
    {
        const uint32_t player = CallVirtual(ctx, base, PPC_LOAD_U32(e), 0x50);
        if (!player || PPC_LOAD_U32(player + 0xC) != 1)
            continue;
        if (!uint8_t(CallVirtual(ctx, base, PPC_LOAD_U32(e + 0xC), 0x18)))
            return false;
        ++drivers;
    }
    return drivers > 0;
}
}

// A driver has finished. The player's finish starts the end race timer; here the last AI driver's does too, or a race
// the player doesn't finish never ends.
PPC_FUNC(TU_SUB(8235B9A8))
{
    const uint32_t coordinator = ctx.r3.u32;
    TU_IMP(8235B9A8)(ctx, base);
    if (!CustomRaceOn() || PPC_LOAD_U32(coordinator + 0x168) != ~0u || !AiFinished(ctx, base, coordinator))
        return;
    PPCContext call = ctx;
    call.r3.u64 = PPC_LOAD_U32(0x829D4280);
    TU_SUB(8226BC60)(call, base); // the game options
    call.r4.u64 = 0x82004A24;     // "EndRaceTimer"
    TU_SUB(825E3488)(call, base);
    Log("custom race: the AI drivers have finished, %u s left", call.r3.u32);
    SetEndTimer(ctx, base, coordinator, call.r3.u32 * 1000);
}

// The end race timer's seconds left. It runs on a real clock: a pause holds it.
PPC_FUNC(TU_SUB(8235AD80))
{
    const uint32_t coordinator = ctx.r3.u32, left = PPC_LOAD_U32(coordinator + 0x168);
    if (left != ~0u && s_pausedCoordinator == coordinator && CustomRaceOn())
        SetEndTimer(ctx, base, coordinator, left);
    TU_IMP(8235AD80)(ctx, base);
}

// CGameType: pause (r4 = 1) or go on. +0x18: paused; +0x3C: its coordinator.
PPC_FUNC(TU_SUB(823532F0))
{
    const uint32_t game = ctx.r3.u32;
    TU_IMP(823532F0)(ctx, base);
    if (!CustomRaceOn())
    {
        s_pausedCoordinator = 0;
        return;
    }
    const uint32_t coordinator = PPC_LOAD_U32(game + 0x3C);
    const bool paused = PPC_LOAD_U8(game + 0x18) != 0;
    if (!paused && s_pausedCoordinator == coordinator && PPC_LOAD_U32(coordinator + 0x168) != ~0u)
        SetEndTimer(ctx, base, coordinator, PPC_LOAD_U32(coordinator + 0x168));
    s_pausedCoordinator = paused ? coordinator : 0;
}
#endif
