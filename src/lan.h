#ifndef NFS4_LAN_H
#define NFS4_LAN_H
#include "xport.h"

#if USE_NET
#include "net.h"
#define LAN_MENU_WORD 30000
#define LAN_GRID 6
#define LAN_CARS 24
#ifdef __cplusplus
class tMenuItem;
struct tMenuCommand;
tMenuItem *LanMenuButton(void);
sint16 LanTrackWord(uint32 stage);
void LanLobby(tMenuCommand &command);
void LanAutoMenu(tMenuCommand &command);
void LanBeginRace(void);
void LanSync(bool publish);
void LanEndRace(void);
extern "C" {
#endif
extern NET_SESSION *lan_room;
extern const char *lan_shortcut;
extern sint32 lan_create;
extern uint32 lan_match, lan_count, lan_local, lan_grid, lan_seed;
extern NET_SESSION_PLAYER lan_drivers[LAN_GRID];
NET_SESSION *lan_open(void);
uint32 lan_list_count(void);
const NET_SESSION_ROOM *lan_listing(uint32 index);
void lan_refresh(void);
void lan_join(uint32 index, const char *password);
void lan_host_room(const char *name, const char *password, const NET_SESSION_SETTINGS *settings);
sint32 lan_connecting(void);
const char *lan_status(void);
void lan_remember(const char *name);
const char *lan_recalled_name(void);
sint32 lan_active(void);
sint32 lan_start(void);
sint32 lan_freeze(void);
void lan_close(void);
void lan_poll(void);
void lan_end(void);
#ifdef __cplusplus
}
#endif
#endif
#endif
