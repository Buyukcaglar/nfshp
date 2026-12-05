// Network race menus (docs/PORTING_PLAN.md, Phase 5): the Main Menu's native "Network" row opens
// these two pages, cloned from the original Options page layout (FlailerResources::CloneOptionsPage)
// like the PC settings pages, but on every platform:
//
//   Network        Host Game / Join Game (local network), Host Online / Join Online (nfs3.xyz),
//                  Leave Session; the value column shows the session's state.
//   Network Games  the games found (local network or the online room); choosing one joins it.
//
// A host then picks Quick Race or a single challenge from the usual menus: with a joined player the
// race becomes a two-player network race (netrace.cpp). A joined player waits in the menus; the
// host's race starts on its machine from whichever menu is showing (main.cpp).
#include "FMenus.hpp"
#include "FEAnim.hpp"
#include "Flags.hpp"
#include "Fred.hpp"
#include "Language.hpp"
#include "indep/inc/NetPlay.hpp"
#include "indep/src/net/Online.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <unordered_map>

namespace hp2::frontend {
namespace {
using Translation=std::array<const char*,6>;
constexpr std::uint32_t FirstRow=0x52e039f3u;
constexpr std::size_t MaxRows=7;
constexpr const char* NetworkPageName="Network";
constexpr const char* GamesPageName="Network Games";

std::size_t LanguageOf(const MainMenuScreenServices& services)
{
    return static_cast<std::size_t>(std::clamp(services.ui->language->currentLanguage,0,5));
}

std::string LocalPlayerName(const MainMenuScreenServices& services)
{
    std::string name;
    if (services.frontend && services.frontend->players[0]) {
        const auto& settings=services.frontend->players[0]->settings;
        const auto* end=std::find(settings.playerName,settings.playerName+sizeof(settings.playerName),char{0});
        name.assign(settings.playerName,end);
    }
    while (!name.empty() && name.back()==' ') name.pop_back();
    if (name.empty()) {
#if defined(__PPU__)
        name="PS3 player";
#elif defined(__vita__)
        name="Vita player";
#else
        name="PC player";
#endif
    }
    return name.substr(0,15); // the lobby's name field holds 15 characters
}

enum class Action { HostLocal,JoinLocal,HostOnline,JoinOnline,Leave };
constexpr Translation Labels[]{
    {"Host Game","Heberger une partie","Spiel eroeffnen","Ospita partita","Crear partida","Skapa spel"},
    {"Join Game","Rejoindre une partie","Spiel beitreten","Unisciti","Unirse a partida","Ga med i spel"},
    {"Host Online","Heberger en ligne","Online eroeffnen","Ospita online","Crear en linea","Skapa online"},
    {"Join Online","Rejoindre en ligne","Online beitreten","Unisciti online","Unirse en linea","Ga med online"},
    {"Leave Session","Quitter la session","Sitzung verlassen","Esci dalla sessione","Salir de la sesion","Lamna sessionen"},
};
constexpr Translation Descriptions[]{
    {"Wait for a player on your local network.","Attendre un joueur sur votre reseau local.",
     "Auf einen Spieler im lokalen Netz warten.","Attendi un giocatore sulla rete locale.",
     "Esperar a un jugador en tu red local.","Vanta pa en spelare i ditt lokala natverk."},
    {"Find a game on your local network.","Trouver une partie sur votre reseau local.",
     "Ein Spiel im lokalen Netz suchen.","Trova una partita sulla rete locale.",
     "Buscar una partida en tu red local.","Hitta ett spel i ditt lokala natverk."},
    {"Wait for a player online (nfs3.xyz).","Attendre un joueur en ligne (nfs3.xyz).",
     "Online auf einen Spieler warten (nfs3.xyz).","Attendi un giocatore online (nfs3.xyz).",
     "Esperar a un jugador en linea (nfs3.xyz).","Vanta pa en spelare online (nfs3.xyz)."},
    {"Find a game online (nfs3.xyz).","Trouver une partie en ligne (nfs3.xyz).",
     "Ein Spiel online suchen (nfs3.xyz).","Trova una partita online (nfs3.xyz).",
     "Buscar una partida en linea (nfs3.xyz).","Hitta ett spel online (nfs3.xyz)."},
    {"End the network session.","Terminer la session reseau.","Die Netzwerksitzung beenden.",
     "Termina la sessione di rete.","Terminar la sesion de red.","Avsluta natverkssessionen."},
};
constexpr Translation Titles[]{
    {"Network","Reseau","Netzwerk","Rete","Red","Natverk"},
    {"Join Game","Rejoindre","Beitreten","Unisciti","Unirse","Ga med"},
};
constexpr Translation Waiting{"Waiting...","En attente...","Warten...","In attesa...","Esperando...","Vantar..."};
constexpr Translation Connecting{"Connecting...","Connexion...","Verbinden...","Connessione...","Conectando...","Ansluter..."};
constexpr Translation Joined{"joined","a rejoint","beigetreten","entrato","se unio","anslot"};
constexpr Translation Searching{"Searching...","Recherche...","Suche...","Ricerca...","Buscando...","Soker..."};
constexpr Translation WaitingHost{"Waiting for the host","Attente de l'hote","Warten auf den Host",
    "Attesa dell'host","Esperando al anfitrion","Vantar pa vardet"};
constexpr Translation HostHint{
    "Now choose Quick Race or a single Challenge.","Choisissez Course rapide ou un Defi simple.",
    "Waehle jetzt Schnelles Rennen oder eine Herausforderung.","Scegli Gara rapida o una Sfida singola.",
    "Elige Carrera rapida o un Desafio.","Valj nu Snabblopp eller en enskild utmaning."};
constexpr Translation JoinHint{
    "The race starts when the host starts it.","La course demarre quand l'hote la lance.",
    "Das Rennen startet, wenn der Host es startet.","La gara parte quando l'host la avvia.",
    "La carrera empieza cuando el anfitrion la inicia.","Loppet startar nar vardet startar det."};
constexpr Translation Online{"Online","En ligne","Online","Online","En linea","Online"};
constexpr Translation Local{"LAN","LAN","LAN","LAN","LAN","LAN"};

class NetworkScreen final:public OptionsScreenBase {
public:
    NetworkScreen(MainMenuScreenServices& services,std::uint32_t screen,bool games)
        :OptionsScreenBase(services,screen),games_(games),
         blurb_(*services.ui,screen,0x75980cf0u,0x75980cf0u,0x70a404ecu)
    {
        auto& resources=*services.ui->resources;
        resources.SetLocalizedText(screen,hashString("PC_OPTIONS_TITLE"),Titles[games_?1:0][Language()]);
        for (std::size_t row=0;row<MaxRows;++row) {
            if (const auto* label=static_cast<const FlailerTextChunk*>(resources.FindObject(screen,FirstRow+static_cast<std::uint32_t>(row),1)))
                labelScale_[row]=label->nativeFitBaseX?label->nativeFitBaseX:label->scaleX;
            if (const auto* value=static_cast<const FlailerTextChunk*>(resources.FindObject(screen,ValueKey(row),1)))
                valueScale_[row]=value->nativeFitBaseX?value->nativeFitBaseX:value->scaleX;
        }
        for (const auto arrow:{0xd1cda594u,0x9345e4a7u,0xedf2e4eeu,0x20d73d01u}) resources.SetObjectVisibility(screen,arrow,0);
        Redraw();
        ShowHint(0);
    }

    static void Callback(ScreenMessage message,ScreenCallbackData* data)
    {
        if (message==ScreenMessage::ScreenActivate) {
            Require(data,"Network page activation requires screen identity");
            auto& services=BoundServices();
            Install(std::make_unique<NetworkScreen>(services,data->key,data->key==hashString(GamesPageName)));
        } else BaseCallback(message,data);
    }

    void HandleEvent(ScreenMessage message,ScreenCallbackData& data) override
    {
        if (message==ScreenMessage::Tick) {
            if (++ticks_%15==0) {Redraw();ShowHint(highlighted_);} // the session's state changes on its own
            blurb_.Animate();
            return;
        }
        const auto row=static_cast<std::size_t>(data.key-FirstRow);
        if (data.key<FirstRow || row>=rows_.size()) return;
        if (message==ScreenMessage::Highlight) {highlighted_=row;ShowHint(row);return;}
        if (message!=ScreenMessage::Select) return;
        auto& services=state_->services;
        const auto name=LocalPlayerName(services);
        if (games_) {
            const auto& found=net::Games();
            if (rows_[row].game<found.size()) net::Join(found[rows_[row].game].address,name);
            Redraw();ShowHint(row);
            return;
        }
        switch (rows_[row].action) {
        case Action::HostLocal: net::OnlineStop();net::Host(name,{});break;
        case Action::HostOnline: StartOnline(name);net::Host(name,{});break;
        case Action::JoinLocal: case Action::JoinOnline:
            if (rows_[row].action==Action::JoinOnline) StartOnline(name); else net::OnlineStop();
            net::Search();
            OpenNetworkGames(services);
            return;
        case Action::Leave: net::Leave();net::OnlineStop();break;
        }
        Redraw();ShowHint(row);
    }

private:
    struct RowContent { Action action{}; std::size_t game=~std::size_t{0}; std::string label,value; bool selectable=true; };

    static std::uint32_t ValueKey(std::size_t row) {return hashString("PC_OPTION_VALUE")+static_cast<std::uint32_t>(row);}
    std::size_t Language() const {return LanguageOf(state_->services);}

    static void StartOnline(const std::string& name)
    {
        net::OnlineSettings settings;settings.name=name;
        net::OnlineStart(settings);
    }

    std::string SessionValue(Action action) const
    {
        const auto phase=net::CurrentPhase();
        const bool online=net::OnlineActive();
        const bool hosting=net::Seat()==0 && (phase==net::Phase::Hosting || phase==net::Phase::Ready);
        const bool mine=(action==Action::HostLocal && hosting && !online) || (action==Action::HostOnline && hosting && online);
        if (!mine) return "";
        if (online && net::OnlineConnecting()) return Connecting[Language()];
        if (phase==net::Phase::Ready) return net::PeerName()+" "+Joined[Language()];
        return Waiting[Language()];
    }

    void BuildRows()
    {
        rows_.clear();
        const auto language=Language();
        if (games_) {
            const auto phase=net::CurrentPhase();
            if (net::Seat()==1 && (phase==net::Phase::Joining || phase==net::Phase::Ready)) {
                RowContent waiting;waiting.label=WaitingHost[language];waiting.value=net::PeerName();waiting.selectable=false;
                rows_.push_back(waiting);return;
            }
            const auto& found=net::Games();
            for (std::size_t i=0;i<found.size() && rows_.size()<MaxRows;++i) {
                RowContent game;game.game=i;game.label=found[i].name;
                game.value=(net::OnlineActive()?Online:Local)[language];
                rows_.push_back(game);
            }
            if (rows_.empty()) {
                RowContent searching;
                searching.label=net::OnlineActive() && net::OnlineConnecting()?Connecting[language]:Searching[language];
                searching.selectable=false;rows_.push_back(searching);
            }
            return;
        }
        for (const auto action:{Action::HostLocal,Action::JoinLocal,Action::HostOnline,Action::JoinOnline}) {
            RowContent row;row.action=action;row.label=Labels[static_cast<std::size_t>(action)][language];
            row.value=SessionValue(action);rows_.push_back(row);
        }
        if (net::CurrentPhase()!=net::Phase::Idle || net::OnlineActive()) {
            RowContent leave;leave.action=Action::Leave;leave.label=Labels[static_cast<std::size_t>(Action::Leave)][language];
            rows_.push_back(leave);
        }
    }

    void Redraw()
    {
        BuildRows();
        auto& services=state_->services;
        auto& resources=*services.ui->resources;
        auto* panel=services.screens->active?services.screens->active->FindFlailerScreen(static_cast<std::int32_t>(state_->screen)):nullptr;
        for (std::size_t row=0;row<MaxRows;++row) {
            const auto key=FirstRow+static_cast<std::uint32_t>(row);
            const bool used=row<rows_.size();
            if (panel && panel->menu)
                if (auto* item=panel->menu->FindItem(key)) {
                    if (used && rows_[row].selectable) item->SetMenuItemState(1); else item->ClearMenuItemState(1);
                }
            resources.SetObjectVisibility(state_->screen,key,used);
            resources.SetObjectVisibility(state_->screen,ValueKey(row),used && !rows_[row].value.empty());
            if (!used) continue;
            SetFittedText(key,rows_[row].label,labelScale_[row],rows_[row].value.empty()?405.0f:233.0f);
            SetFittedText(ValueKey(row),rows_[row].value,valueScale_[row],168.0f);
        }
        ShowRowBars(resources);
        // The cloned page keeps its menu's current item: keep the highlight on a row in use and
        // selectable (the first one; row 0 when none is, as for "Searching...").
        if (panel && panel->menu) {
            const auto* current=panel->menu->current;
            const auto at=current?static_cast<std::size_t>(current->objectKey-FirstRow):MaxRows;
            if (at>=rows_.size() || !rows_[at].selectable) {
                std::size_t first=0;
                while (first<rows_.size() && !rows_[first].selectable) ++first;
                highlighted_=first<rows_.size()?first:0;
                panel->menu->SetActiveMenuItem(FirstRow+static_cast<std::uint32_t>(highlighted_));
            } else highlighted_=at;
        }
    }

    // The blurb restarts its animation on new text: only when the hint changes.
    void ShowHint(std::size_t row)
    {
        const auto language=Language();
        const char* hint=nullptr;
        if (games_) {
            hint=net::Seat()==1 && net::CurrentPhase()!=net::Phase::Idle?JoinHint[language]:
                Descriptions[static_cast<std::size_t>(net::OnlineActive()?Action::JoinOnline:Action::JoinLocal)][language];
        } else if (row<rows_.size()) {
            const auto action=rows_[row].action;
            const bool hosting=net::Seat()==0 && net::CurrentPhase()==net::Phase::Ready;
            hint=hosting && (action==Action::HostLocal || action==Action::HostOnline)?HostHint[language]:
                Descriptions[static_cast<std::size_t>(action)][language];
        }
        if (!hint || hint==hint_) return;
        hint_=hint;blurb_.NewText(hint);
    }

    void SetFittedText(std::uint32_t key,const std::string& text,float scale,float width)
    {
        auto& resources=*state_->services.ui->resources;
        auto* object=static_cast<FlailerTextChunk*>(resources.FindObject(state_->screen,key,1));
        if (!object || !scale) return;
        resources.SetLocalizedText(state_->screen,key,text.c_str());
        if (!object->nativeFitBaseX) {object->nativeFitBaseX=scale;object->nativeFitBaseY=object->scaleY;}
        object->SetScaleX(scale);
        const auto measured=resources.ScaledTextWidth(*object,state_->services.ui->language);
        const auto fit=measured>width?width/measured:1.0f;
        object->SetScaleX(scale*fit);object->SetScaleY(object->nativeFitBaseY*fit);
    }

    // As on the PC pages: rows not in use hide their highlight strip and separator bar.
    void ShowRowBars(FlailerResources& resources)
    {
        auto* screen=resources.FindScreen(state_->screen);
        if (!screen) return;
        std::array<std::uint32_t,MaxRows> rowParents{};
        for (auto* object=screen->objects.next;object!=&screen->objects;object=object->next)
            if (object->kind==1 && object->key>=FirstRow && object->key<FirstRow+MaxRows)
                rowParents[object->key-FirstRow]=object->parentKey;
        const std::size_t used=rows_.size();
        const float lastRow=100.0f+37.0f*static_cast<float>(used>0?used-1:0);
        for (auto* object=screen->objects.next;object!=&screen->objects;object=object->next) {
            if (object->kind!=2) continue;
            bool rowObject=false,inUse=false;
            if (object->key==0xaa5d7d3fu) {rowObject=true;inUse=object->topLeftY<=lastRow;}
            for (std::size_t row=0;row<rowParents.size();++row)
                if (rowParents[row] && object->parentKey==rowParents[row]) {rowObject=true;inUse=row<used;}
            if (!rowObject) continue;
            const auto authored=authoredRowVisibility_.emplace(object,object->visible).first->second;
            object->visible=inUse?authored:0;
        }
    }

    bool games_;
    FlailerAnimatedBlurb blurb_;
    std::vector<RowContent> rows_;
    std::array<float,MaxRows> labelScale_{},valueScale_{};
    std::unordered_map<const FlailerObjectChunk*,std::uint8_t> authoredRowVisibility_;
    std::size_t highlighted_=0;
    std::uint32_t ticks_=0;
    const char* hint_=nullptr;
};

// Main Menu's select/enter items and Options' "Back to Main Menu".
constexpr std::int32_t NetworkHelpItems[]={800001,800002,800059,0};

void ClonePages(MainMenuScreenServices& services)
{
    for (const auto* name:{NetworkPageName,GamesPageName})
        services.ui->resources->CloneOptionsPage(hashString(name),MaxRows);
}
} // namespace

std::array<FlailerScreenConfig,2>& NetworkScreenConfigurations()
{
    static auto configurations=[] {
        std::array<FlailerScreenConfig,2> result{};
        const char* names[]{NetworkPageName,GamesPageName};
        for (std::size_t i=0;i<result.size();++i) {
            result[i].name=names[i];
            result[i].callback=&NetworkScreen::Callback;
            result[i].screenCount=1;
            result[i].screenIds[0]=static_cast<std::int32_t>(hashString(names[i]));
            result[i].helpItems=NetworkHelpItems;
        }
        return result;
    }();
    return configurations;
}

void OpenNetworkMenu(MainMenuScreenServices& services)
{
    ClonePages(services);
    services.screens->ChangeToScreen(NetworkPageName,true);
}

void OpenNetworkGames(MainMenuScreenServices& services)
{
    ClonePages(services);
    services.screens->ChangeToScreen(GamesPageName,true);
}

const char* NetworkMenuStatus(const MainMenuScreenServices& services)
{
    static std::string text;
    const auto language=LanguageOf(services);
    const auto phase=net::CurrentPhase();
    if (phase==net::Phase::Idle) return nullptr;
    if (net::OnlineActive() && net::OnlineConnecting()) return Connecting[language];
    if (phase==net::Phase::Ready) {
        text=net::PeerName()+" "+Joined[language]+(net::Seat()==0?std::string(". ")+HostHint[language]:std::string(". ")+JoinHint[language]);
        return text.c_str();
    }
    if (phase==net::Phase::Hosting) return Waiting[language];
    return nullptr;
}

} // namespace hp2::frontend
