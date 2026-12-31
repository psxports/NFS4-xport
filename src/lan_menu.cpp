#include <stdio.h>
#include <string.h>
#include "lan.h"
#if USE_NET
#include "frontend/common/femenudefs.h"
#include "frontend/common/fedialog.h"
#include "frontend/common/fefades.h"
#include "frontend/common/femenuextended.h"
#include "frontend/common/fetools.h"
#include "frontend/psx/psxfront.h"
#include "game/psx/textpix.h"
#include "frontend/common/fetextrender.h"
#include "game/common/audiocmn.h"
#include "game/common/frame.h"
#include "game/common/nfs3.h"
#include "game/common/textsys.h"

static const char alphabet[] = "ABCDEFGHIJ" "KLMNOPQRST" "UVWXYZ0123" "456789 -+<";
static char driver[17];
static bool setupDone;
static uint32 lastMatch;

static uint32 Choice()
{
    uint32 car = (uint8)frontEnd.playerCar[0];
    if (car >= LAN_CARS)
        return 0;
    const tCarInfo &info = carManager.fCars[car];
    uint32 paint = info.fCarClass == cct_CopCar ? frontEnd.carCountry[0][(uint8)info.fCarID] : frontEnd.carColors[0][(uint8)info.fCarID];
    return car + LAN_CARS * (paint % 10);
}

static void ApplyRules(const NET_SESSION_SETTINGS &settings)
{
    frontEnd.gameMode = frontEnd.carListType = frontEnd.pinkSlipsTrackIndex = 0;
    frontEnd.track[0] = (char)settings.stage;
    uint32 rules = settings.score_limit;
    frontEnd.raceType = rules & 1;
    frontEnd.lapind[0] = (rules >> 1) & 1;
    frontEnd.trackdirection[0] = (rules >> 2) & 1;
    frontEnd.trackmirrored[0] = (rules >> 3) & 1;
    frontEnd.timeOfDay[0] = (rules >> 4) & 1;
    frontEnd.weather[0] = (rules >> 5) & 1;
    frontEnd.skillLevel = (char)(((rules >> 6) & 3) % 3);
    frontEnd.damage = (rules >> 8) & 1;
    frontEnd.catchup = (rules >> 9) & 1;
    frontEnd.oppNumber = 0;
}

static void Configure()
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    NET_SESSION_SETTINGS settings = v->room.settings;
    settings.stage = (uint8)frontEnd.track[0];
    settings.score_limit = frontEnd.raceType | (frontEnd.lapind[0] << 1) | ((frontEnd.trackdirection[0] & 1) << 2) |
        ((frontEnd.trackmirrored[0] & 1) << 3) | ((frontEnd.timeOfDay[0] & 1) << 4) | ((frontEnd.weather[0] & 1) << 5) |
        (frontEnd.skillLevel << 6) | ((frontEnd.damage & 1) << 8) | ((frontEnd.catchup & 1) << 9);
    net_session_configure(lan_room, v->room.directory.name, 0, &settings);
}

class LanDialog;
static LanDialog *editor;
static void ReceiveText(const XPORT_TEXT_FRAME *frame);

class LanDialog : public tDialogYesNo
{
public:
    NET_SESSION *room;
    enum Field { None, Name, Password, Message, Driver };
    Field editing;
    char name[33], password[33], entry[33];
    uint32 cursor, letter;
    uint64 refresh;
    bool ready, ownerReady, inside, bots, replace, shortcut;
    uint32 observedRules, observedTrack;

    LanDialog() : room(lan_open()), editing(None), cursor(0), letter(0), refresh(0),
                  ready(false), ownerReady(false), inside(lan_active() != 0), bots(true), replace(false), shortcut(lan_shortcut != 0)
    {
        ReturnValue = 0;
        MaxW = 456;
        MaxH = 190;
        strcpy(name, shortcut ? lan_shortcut : "High Stakes");
        lan_shortcut = 0;
        password[0] = entry[0] = 0;
        if (inside)
        {
            observedRules = net_session_view(room)->room.settings.score_limit;
            observedTrack = net_session_view(room)->room.settings.stage;
            net_session_select(room, Choice(), driver, 0);
        }
    }

    void CalculateDimensions(void)
    {
        tDialogMessageString::CalculateDimensions();
    }

    void Text(sint16 x, sint16 y, const char *label, tMenuTextType type, sint16 align = 0, sint16 limit = 428, bool highlight = false)
    {
        char text[80];
        snprintf(text, sizeof(text), "%.76s", label);
        FETextRender::SetFont(textDefinitions[type][0]);
        s_lower(text);
        size_t length = strlen(text);
        if (textpixels(text) > limit)
        {
            while (length && textnpixels(text, (sint32)length) > limit - 18)
            {
                --length;
            }
            strcpy(text + length, "...");
        }
        FETextRender::FullText(text, x, (sint16)(top + y), type, highlight ? textState_Hilighted : textState_Selected, align);
    }

    void Button(sint16 x, sint16 y, sint16 w, const char *label, bool selected)
    {
        Text(x + 10, y, label, textType_FlybyHelp, 0, w - 20, selected);
        PSX_RECT rect = {x, (sint16)(top + y - 4), w, 11};
        MenuNFS4::DrawTextBox(-1, rect, w, 0, 0, false, false);
    }

    void Control(sint16 x, uint16 button, const char *label)
    {
        FeTools::DrawPSXButton(0x41, button, x, top + 172);
        Text(x + 22, 172, label, textType_PopUpText);
    }

    void Divider(sint16 y)
    {
        PSXDrawBrightEndLine(kRGBVals[12], 42, top + y, 428, 1, 3, 0, 20);
    }

    void Edit(Field field)
    {
        editing = field;
        strcpy(entry, field == Name ? name : field == Driver ? driver : field == Password ? password : "");
        replace = entry[0] != 0;
        letter = 0;
        editor = this;
        xport_text_receiver(ReceiveText);
        xport_text_capture(1);
    }

    void EndEdit(bool accept)
    {
        if (accept && (editing == Name || editing == Driver) && !entry[strspn(entry, " ")])
            return;
        if (accept && editing == Name)
            strcpy(name, entry);
        if (accept && editing == Driver)
            snprintf(driver, sizeof(driver), "%.16s", entry);
        if (accept && editing == Password)
            strcpy(password, entry);
        if (accept && editing == Message && entry[0] && net_session_chat(room, entry) != NET_OK)
            return;
        editing = None;
        editor = 0;
        xport_text_receiver(0);
        xport_text_capture(0);
    }

    void Type(char ch)
    {
        if (replace)
        {
            replace = false;
            entry[0] = 0;
        }
        size_t length = strlen(entry);
        if (!ch && length)
            entry[length - 1] = 0;
        else if (ch && length < (editing == Driver ? 16u : 32u))
        {
            entry[length] = ch;
            entry[length + 1] = 0;
        }
    }

    void DrawEditor()
    {
        char line[70];
        Text(256, 30, editing == Name ? "Server name" : editing == Password ? "Password" : editing == Driver ? "Driver name" : "Chat", textType_ScreenInfoHeader, 2);
        snprintf(line, sizeof(line), "%s_", entry);
        if (editing == Password)
            memset(line, '*', strlen(entry));
        Text(256, 48, line, textType_PopUpTitle, 2);
        for (uint32 i = 0; i < 40; ++i)
        {
            char cell[5] = {alphabet[i], 0};
            if (i == 36) strcpy(cell, "SP");
            if (i == 37) strcpy(cell, "DEL");
            if (i == 38) strcpy(cell, "OK");
            if (i == 39) strcpy(cell, "ESC");
            sint16 x = (sint16)(76 + 40 * (i % 10));
            sint16 y = (sint16)(76 + 20 * (i / 10));
            Text(x, y, cell, textType_Options, 2, 36, i == letter);
            if (i == letter)
                PSXDrawSquare(kRGBVals[5], x - 18, top + y - 3, 36, 12);
        }
        Control(54, 8, editing == Message ? "Send" : "Accept");
        Control(202, 0x8000, "Delete");
        Control(366, 0x1000, "Cancel");
    }

    void Create()
    {
        NET_SESSION_SETTINGS settings;
        net_session_defaults(&settings);
        settings.maximum = LAN_GRID;
        settings.fill_bots = bots;
        // directory admits chat members, the frozen grid admits no late drivers
        settings.join_in_progress = 1;
        settings.score_limit = 0;
        lan_host_room(name, password, &settings);
    }

    void Browser(void)
    {
        char line[80];
        if (shortcut && !lan_connecting())
        {
            if (lan_create)
            {
                Create();
                shortcut = false;
            }
            else if (xport_frame() >= refresh)
            {
                for (uint32 i = 0; i < lan_list_count(); ++i)
                    if (lan_listing(i)->compatible && !strcmp(lan_listing(i)->directory.name, name))
                    {
                        lan_join(i, password);
                        shortcut = false;
                        break;
                    }
                if (shortcut)
                    lan_refresh();
                refresh = xport_frame() + FIELD_RATE;
            }
        }
        if (cursor >= 6 + lan_list_count())
            cursor = 0;
        Button(42, 32, 150, "Server name", cursor == 0);
        Text(52, 43, name, textType_PopUpText, 0, 140);
        Button(42, 58, 150, "Password", cursor == 1);
        Text(52, 69, password[0] ? "********" : "None", textType_PopUpText);
        Button(42, 84, 150, "Driver", cursor == 2);
        Text(52, 95, driver[0] ? driver : "Auto", textType_PopUpText, 0, 140);
        Button(42, 110, 150, bots ? "Bots    On" : "Bots    Off", cursor == 3);
        Button(42, 130, 150, "Create server", cursor == 4);
        Button(42, 150, 150, "Refresh", cursor == 5);
        uint32 count = lan_list_count();
        snprintf(line, sizeof(line), "Servers    %u", count);
        Text(210, 31, line, textType_ScreenInfoHeader);
        uint32 first = cursor > 9 ? cursor - 9 : 0;
        for (uint32 i = first; i < count && i < first + 4; ++i)
        {
            const NET_SESSION_ROOM &listing = *lan_listing(i);
            const NET_ROOM_INFO &r = listing.directory;
            sint16 y = (sint16)(50 + 29 * (i - first));
            bool selected = cursor == i + 6;
            Text(210, y, r.name, textType_TrackRecords, 0, 196, selected);
            snprintf(line, sizeof(line), "%u/%u", r.players, r.maximum);
            Text(466, y, line, textType_PopUpText, 1);
            sint16 track = LanTrackWord(listing.settings.stage);
            snprintf(line, sizeof(line), "%s   %s", listing.settings.score_limit & 1 ? "Pursuit" : "Race", track < 0 ? "?" : TextSys::Word(track));
            Text(210, y + 11, line, textType_PopUpText, 0, 154);
            Text(466, y + 11, !listing.compatible ? "Version" : r.players >= r.maximum ? "Full" : r.playing ? "Lobby only" : r.protected_room ? "Locked" : "Open", textType_PopUpText, 1);
            if (selected)
                PSXDrawSquare(kRGBVals[5], 205, top + y - 4, 265, 24);
        }
        if (!count)
            Text(336, 93, "No servers found", textType_PopUpText, 2);
        if (cursor >= 6)
        {
            const NET_SESSION_ROOM &selected = *lan_listing(cursor - 6);
            if (!selected.compatible)
                Text(54, 172, "Different game version", textType_ScreenInfoHeader);
            else if (selected.directory.players >= selected.directory.maximum)
                Text(54, 172, "Server full", textType_ScreenInfoHeader);
            else
                Control(54, 0x4000, selected.directory.playing ? "Join lobby" : "Join");
        }
        Control(366, 0x1000, "Back");
    }

    void Finish(sint16 result)
    {
        ReturnValue = result;
        ReadyToReturnValue = 1;
    }

    void DrawRoom(const NET_SESSION_VIEW *v)
    {
        char line[80];
        bool host = v->token == v->room.directory.host;
        bool playing = v->room.directory.playing != 0;
        if (!inside)
        {
            inside = true;
            observedRules = v->room.settings.score_limit;
            observedTrack = v->room.settings.stage;
            if (lan_recalled_name()[0])
                strcpy(driver, lan_recalled_name());
            if (!driver[0])
            {
                uint32 number = v->player_count;
                for (uint32 i = 0; i < v->player_count; ++i)
                    if (v->players[i].token == v->token && v->players[i].slot < LAN_GRID)
                        number = v->players[i].slot + 1;
                snprintf(driver, sizeof(driver), "Driver%u", number);
            }
            lan_remember(driver);
            lastMatch = playing ? v->match : 0;
            net_session_select(room, Choice(), driver, 0);
            if (!playing)
                Finish(2);
        }
        if (!playing && !setupDone)
            Finish(2);
        if (!playing && !ReadyToReturnValue)
        {
            bool changed = observedRules != v->room.settings.score_limit || observedTrack != v->room.settings.stage;
            bool automatic = host && (uint8)frontEnd.playerCar[0] < LAN_CARS;
            if (changed || automatic != ownerReady)
            {
                // the owner confirms the car in setup, guests confirm readiness in the lobby
                if (net_session_select(room, Choice(), driver, automatic) == NET_OK)
                {
                    ready = ownerReady = automatic;
                    observedRules = v->room.settings.score_limit;
                    observedTrack = v->room.settings.stage;
                }
            }
        }
        if (playing && ready && v->match != lastMatch && lan_freeze())
        {
            lastMatch = lan_match;
            Finish(1);
        }
        frontEnd.pinkSlipsTrackIndex = 0;
        frontEnd.track[0] = (char)v->room.settings.stage;
        Text(42, 30, v->room.directory.name, textType_PopUpTitle, 0, 204);
        snprintf(line, sizeof(line), "%s   %s", v->room.settings.score_limit & 1 ? "Pursuit" : "Race", TextSys::Word(menuDefs->iteratorTrack.TextValue(kPlayerOne)));
        Text(470, 30, line, textType_PopUpText, 1, 214);
        if (playing)
            Text(42, 44, "Race in progress    Waiting for next start", textType_ScreenInfoHeader);
        else
        {
            snprintf(line, sizeof(line), "%u/%u drivers    Bots %s    %u laps", v->player_count, v->room.settings.score_limit & 1 ? 4u : 6u, v->room.settings.fill_bots ? "On" : "Off", v->room.settings.score_limit & 2 ? 4u : 2u);
            Text(42, 44, line, textType_PopUpText);
        }
        for (uint32 i = 0; i < v->player_count && i < LAN_GRID; ++i)
        {
            const NET_SESSION_PLAYER &p = v->players[i];
            const tCarInfo &info = carManager.fCars[p.choice % LAN_CARS];
            bool compact = v->player_count > 3;
            sint16 x = (sint16)(42 + (compact ? (i % 2) * 220 : 0));
            sint16 y = (sint16)(61 + (compact ? i / 2 : i) * 14);
            Text(x, y, p.name, textType_TrackRecords, 0, compact ? 70 : 164, p.token == v->token);
            Text(x + (compact ? 74 : 176), y, TextSys::Word(389 + (sint8)info.fCarID), textType_PopUpText, 0, compact ? 88 : 196);
            const char *status = playing ? (p.slot < NET_SESSION_CAPACITY ? "Race" : "Wait") :
                p.token == v->room.directory.host ? "Host" : p.ready ? "OK" : "...";
            Text(compact ? x + 208 : 470, y, status, textType_TrackRecords, 1, 50, p.ready != 0);
        }
        Divider(101);
        uint32 first = v->chat_count > 3 ? v->chat_count - 3 : 0;
        for (uint32 i = first; i < v->chat_count; ++i)
        {
            sint16 y = (sint16)(108 + (i - first) * 12);
            Text(42, y, v->chat[i].name, textType_ScreenInfoHeader, 0, 92);
            Text(142, y, v->chat[i].text, textType_PopUpText, 0, 328);
        }
        if (!playing)
        {
            Control(54, host ? 8 : 0x4000, host ? "Start Game" : ready ? "Unready" : "Ready");
            Text(42, 150, host ? "L1  Setup    R1  Bots" : "L1  Change car", textType_ScreenInfoHeader);
            if ((v->room.settings.score_limit & 1) && v->player_count > 4)
                Text(470, 150, "Pursuit needs 2 police slots", textType_PopUpText, 1, 238);
        }
        Control(222, 0x8000, "Chat");
        Control(366, 0x1000, "Leave");
    }

    void Draw(void)
    {
        room = lan_room;
        const NET_SESSION_VIEW *v = net_session_view(room);
        if (inside && !v->admitted)
            Finish(0);
        CalculateDimensions();
        if (fFullyOpen && !ReadyToReturnValue)
        {
            Text(42, 9, lan_status(), textType_PopUpTitle);
            Divider(21);
            Divider(164);
            if (editing != None && ready && v->room.directory.playing)
                EndEdit(false);
            if (editing != None)
                DrawEditor();
            else if (!v->admitted)
                Browser();
            else
                DrawRoom(v);
            if (!v->admitted && (lan_connecting() || v->error[0]))
                Text(466, 9, lan_connecting() ? "Connecting" : v->error, textType_ScreenInfoHeader, 1, 244);
        }
        tDialogBase::Draw();
    }

    void ProcessInput(tPlayer player, tInputKeyType &key, tMenuCommand &)
    {
        room = lan_room;
        if (player != kPlayerOne || !fFullyOpen || key == kInput_KeyType_AlreadyProcessed)
            return;
        const NET_SESSION_VIEW *v = net_session_view(room);
        if (editing != None)
        {
            if (key == kInput_KeyType_Left) letter = (letter + 39) % 40;
            if (key == kInput_KeyType_Right) letter = (letter + 1) % 40;
            if (key == kInput_KeyType_Up) letter = (letter + 30) % 40;
            if (key == kInput_KeyType_Down) letter = (letter + 10) % 40;
            if (key == kInput_KeyType_Square) Type(0);
            if (key == kInput_KeyType_Cross)
            {
                if (letter >= 38) EndEdit(letter == 38);
                else Type(letter == 37 ? 0 : alphabet[letter]);
            }
            if (key == kInput_KeyType_Start || key == kInput_KeyType_Triangle)
                EndEdit(key == kInput_KeyType_Start);
        }
        else if (key == kInput_KeyType_Triangle)
            Finish(0);
        else if (v->admitted)
        {
            bool host = v->token == v->room.directory.host;
            if (key == kInput_KeyType_Square)
                Edit(Message);
            if (!v->room.directory.playing && !v->busy)
            {
                if (!host && key == kInput_KeyType_Cross && net_session_select(room, Choice(), driver, !ready) == NET_OK)
                    ready = !ready;
                if (host && ownerReady && key == kInput_KeyType_Start && v->player_count >= 2 && (!(v->room.settings.score_limit & 1) || v->player_count <= 4) && net_session_can_start(room))
                    net_session_start(room);
                if (key == kInput_KeyType_L1)
                {
                    net_session_select(room, Choice(), driver, 0);
                    Finish(2);
                }
                if (host && key == kInput_KeyType_R1)
                {
                    NET_SESSION_SETTINGS settings = v->room.settings;
                    settings.fill_bots = !settings.fill_bots;
                    net_session_configure(room, v->room.directory.name, 0, &settings);
                }
            }
        }
        else if (!lan_connecting())
        {
            shortcut = false;
            if (key == kInput_KeyType_Right && cursor < 6 && lan_list_count())
                cursor = 6;
            else if (key == kInput_KeyType_Left && cursor >= 6)
                cursor = 5;
            else if (key == kInput_KeyType_Up)
                cursor = cursor ? cursor - 1 : 5 + lan_list_count();
            if (key == kInput_KeyType_Down)
                cursor = (cursor + 1) % (6 + lan_list_count());
            if (key == kInput_KeyType_Cross)
            {
                if (cursor < 3)
                    Edit(cursor == 0 ? Name : cursor == 1 ? Password : Driver);
                else if (cursor == 3)
                    bots = !bots;
                else if (cursor == 4)
                    Create();
                else if (cursor == 5)
                    lan_refresh();
                else if (cursor - 6 < lan_list_count())
                {
                    const NET_SESSION_ROOM &candidate = *lan_listing(cursor - 6);
                    if (candidate.compatible && candidate.directory.players < candidate.directory.maximum)
                        lan_join(cursor - 6, password);
                }
            }
        }
        AudioCmn::PlayFESFX(5);
        key = kInput_KeyType_AlreadyProcessed;
    }
};

// consume every platform publication including those between frontend redraws
static void ReceiveText(const XPORT_TEXT_FRAME *frame)
{
    if (!editor)
        return;
    for (uint32 i = 0; i <= XPORT_TEXT_LIMIT; ++i)
    {
        for (uint32 j = 0; j < frame->erase[i]; ++j)
            editor->Type(0);
        if (!frame->text[i])
            break;
        editor->Type(frame->text[i]);
    }
    if (frame->action)
        editor->EndEdit(frame->action == XPORT_TEXT_ACCEPT);
}

static void Multiplayer(tMenuCommand &command)
{
    command.type = kMenu_Command_None;
    if (!lan_active())
    {
        if (lan_room)
            lan_close();
        setupDone = false;
    }
    LanDialog dialog;
    if (!dialog.room)
        return;
    sint16 result = dialog.Run();
    dialog.EndEdit(false);
    if (!result || !lan_active())
    {
        if (dialog.inside && setupDone)
        {
            command.type = kMenu_Command_GoToMenuOneWay;
            command.nextMenu = &menuDefs->menuMain;
        }
        lan_close();
        return;
    }
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    ApplyRules(v->room.settings);
    if (result == 1)
    {
        frontEnd.oppNumber = 2;
        uint32 choice = lan_drivers[lan_local].choice;
        uint32 car = choice % LAN_CARS;
        frontEnd.playerCar[0] = (char)car;
        const tCarInfo &info = carManager.fCars[car];
        if (info.fCarClass == cct_CopCar)
            frontEnd.carCountry[0][(uint8)info.fCarID] = (char)(choice / LAN_CARS);
        else
            frontEnd.carColors[0][(uint8)info.fCarID] = (char)(choice / LAN_CARS);
        command.type = kMenu_Command_StartRace;
    }
    else
    {
        command.type = kMenu_Command_GoToMenu;
        MenuExtended::SetOnePlayer(command);
        if (v->token == v->room.directory.host)
            command.nextMenu = &menuDefs->lanModes;
        else
            MenuExtended::GoToCarSelect(command);
    }
}

void LanLobby(tMenuCommand &command)
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (v->token == v->room.directory.host)
        Configure();
    setupDone = true;
    Multiplayer(command);
}

void LanAutoMenu(tMenuCommand &command)
{
    Multiplayer(command);
}

tMenuItem *LanMenuButton(void)
{
    static tMenuItemGoToMenuNFS4Button button(LAN_MENU_WORD, 0, Multiplayer, 40, 10);
    return &button;
}
#endif
