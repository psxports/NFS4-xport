#include "lan.h"
#if USE_NET
#include <stdlib.h>
#include <string.h>

static const NET_SESSION_CONFIG config = {
    "nfs4", "N4RM", "N4PK", "N4LN", 8, 10, LAN_CARS * 10, 0x4e344c4e, 38494, xport_frame, 0, 1, NET_SESSION_SPARSE
};
NET_SESSION *lan_room;
const char *lan_shortcut;
sint32 lan_create;
uint32 lan_match, lan_count, lan_local, lan_grid, lan_seed;
NET_SESSION_PLAYER lan_drivers[LAN_GRID];
#if defined(_WIN32)
static XportQuitHandoff previousQuit;
#endif
static uint32 ending;
static uint64 sampleAt;
static uint32 directPeers, relayPeers;

const char *lan_status(void)
{
    if (relayPeers && directPeers)
        return "MULTIPLAYER   /   P2P + RELAY";
    if (relayPeers)
        return "MULTIPLAYER   /   RELAY";
    return directPeers ? "MULTIPLAYER   /   P2P" : "MULTIPLAYER";
}

static void sample_routes(const NET_SESSION_VIEW *v)
{
    uint64 field = xport_frame();
    if (field < sampleAt)
        return;
    sampleAt = field + FIELD_RATE;
    directPeers = relayPeers = 0;
    for (uint32 i = 0; i < v->player_count; ++i)
    {
        NET_STATS stats;
        uint32 token = v->players[i].token;
        if (token != v->token && net_session_peer_stats(lan_room, token, &stats) == NET_OK &&
            stats.sent_messages && stats.received_messages)
        {
            directPeers += stats.relay == 0;
            relayPeers += stats.relay == 1;
        }
    }
}

// both lists are borrowed until the next session poll
typedef struct Listing
{
    const NET_SESSION_ROOM *room;
    NET_SESSION *route;
    NET_SESSION *alternate;
} Listing;
static Listing listed[2 * NET_SESSION_ROOMS];
static uint32 listedCount;
static NET_SESSION *local, *online, *alternate;
static uint64 deadline, retryAt, retryUntil;
static NET_SESSION_SETTINGS draft;
static char roomName[33], roomPassword[33], joining[37];
static uint32 resumed;

typedef struct Membership
{
    char id[37], name[17];
    uint32 token, generation;
} Membership;
static Membership remembered[12];

#if AP_WEB
#include <emscripten.h>

EM_JS(void, web_history, (void *data, int size, int writing), {
    try {
        const key = "NFS4.rooms.v1";
        if (writing) {
            localStorage.setItem(key, btoa(String.fromCharCode(...HEAPU8.subarray(data, data + size))));
        } else {
            const bytes = atob(localStorage.getItem(key) || "");
            if (bytes.length === size)
                for (let i = 0; i < size; ++i)
                    HEAPU8[data + i] = bytes.charCodeAt(i);
        }
    } catch (e) {
        // keep the in-memory identity when browser storage is disabled
    }
});
#else
static FILE *history(const char *mode)
{
    char path[512];
    const char *base = getenv("APPDATA");
    if (!base || strlen(base) + 32 >= sizeof(path))
        return NULL;
    snprintf(path, sizeof(path), "%s/xport/NFS4.rooms", base);
    return xport_fopen(path, mode);
}
#endif

static const Membership *recall(const char *id)
{
    for (uint32 i = 0; i < 12; ++i)
        if (remembered[i].token && !memcmp(remembered[i].id, id, 37))
            return &remembered[i];
    return NULL;
}

const char *lan_recalled_name(void)
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    const Membership *saved = recall(v->room.directory.id);
    return saved && saved->token == v->token ? saved->name : "";
}

void lan_remember(const char *name)
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    const char *id = v->room.directory.id;
    uint32 generation = net_session_connection(lan_room, v->token);
    if (!v->admitted || !generation || !v->token)
        return;
    const Membership *old = recall(id);
    if (old && old->token == v->token && old->generation > generation)
        return;
    uint32 index = old ? (uint32)(old - remembered) : 11;
    memmove(remembered + 1, remembered, index * sizeof(Membership));
    memcpy(remembered->id, id, 37);
    snprintf(remembered->name, sizeof(remembered->name), "%.16s", name);
    remembered->token = v->token;
    remembered->generation = generation;
#if AP_WEB
    web_history(remembered, sizeof(remembered), 1);
#else
    FILE *f = history("wb");
    if (f)
    {
        fwrite(remembered, 1, sizeof(remembered), f);
        fclose(f);
    }
#endif
}

static void merge(NET_SESSION *source)
{
    if (!source)
        return;
    const NET_SESSION_VIEW *v = net_session_view(source);
    for (uint32 i = 0; i < v->room_count; ++i)
    {
        const NET_SESSION_ROOM *candidate = v->rooms + i;
        uint32 j;
        for (j = 0; j < listedCount; ++j)
            if (!strcmp(listed[j].room->directory.id, candidate->directory.id))
                break;
        Listing *entry = listed + j;
        if (j == listedCount)
        {
            ++listedCount;
            entry->alternate = NULL;
        }
        else if (entry->room->compatible || !candidate->compatible)
        {
            if (candidate->compatible && source != entry->route)
                entry->alternate = source;
            continue;
        }
        entry->room = candidate;
        entry->route = source;
    }
}

uint32 lan_list_count(void)
{
    return listedCount;
}

const NET_SESSION_ROOM *lan_listing(uint32 index)
{
    return index < listedCount ? listed[index].room : NULL;
}

void lan_refresh(void)
{
    if (local)
        net_session_refresh(local);
    if (online)
        net_session_refresh(online);
}

sint32 lan_connecting(void)
{
    return deadline || retryAt || net_session_view(lan_room)->busy;
}

void lan_join(uint32 index, const char *password)
{
    if (index >= listedCount || lan_connecting() || lan_active())
        return;
    const Listing *entry = listed + index;
    const Membership *saved = recall(entry->room->directory.id);
    retryUntil = xport_frame() + 15 * FIELD_RATE;
    resumed = saved ? saved->token : 0;
    lan_room = entry->route;
    alternate = entry->alternate;
    memcpy(joining, entry->room->directory.id, sizeof(joining));
    snprintf(roomPassword, sizeof(roomPassword), "%s", password);
    net_session_join(lan_room, joining, roomPassword, resumed);
}

static void create_on(NET_SESSION *route)
{
    lan_room = route;
    if (net_session_create(route, roomName, roomPassword, &draft) == NET_ERROR_STATE && route == online && local)
    {
        lan_room = local;
        net_session_create(local, roomName, roomPassword, &draft);
    }
    memset(roomPassword, 0, sizeof(roomPassword));
}

void lan_host_room(const char *name, const char *password, const NET_SESSION_SETTINGS *settings)
{
    if (lan_connecting() || lan_active())
        return;
    draft = *settings;
    joining[0] = 0;
    snprintf(roomName, sizeof(roomName), "%s", name);
    snprintf(roomPassword, sizeof(roomPassword), "%s", password);
    if (local && online && !net_session_directory_ready(online))
    {
        net_session_refresh(online);
        deadline = xport_frame() + 2 * FIELD_RATE;
        return;
    }
    create_on(online ? online : local);
}

static void browse(void)
{
    if (deadline)
    {
        sint32 ready = net_session_directory_ready(online);
        if (ready || net_session_view(online)->error[0] || xport_frame() >= deadline)
        {
            // choose one authority before submitting the create request
            deadline = 0;
            create_on(ready ? online : local);
        }
    }
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (retryAt && xport_frame() >= retryAt)
    {
        retryAt = 0;
        net_session_join(lan_room, joining, roomPassword, resumed);
    }
    else if (!retryAt && joining[0] && !v->busy && v->error[0])
    {
        // let the previous connection expire without discarding its identity
        if (resumed && !strcmp(v->error, "already_connected") && xport_frame() < retryUntil)
            retryAt = xport_frame() + FIELD_RATE;
        else if (resumed && !strcmp(v->error, "member_not_found"))
            resumed = 0;
        else if (alternate && (!strcmp(v->error, "LAN timeout") || !strcmp(v->error, "LAN connection failed")))
        {
            lan_room = alternate;
            alternate = NULL;
        }
        else
            joining[0] = 0;
        if (joining[0] && !retryAt)
            net_session_join(lan_room, joining, roomPassword, resumed);
    }
    listedCount = 0;
    merge(local);
    merge(online);
}

#if defined(_WIN32)
static void quit_lan(void)
{
    lan_close();
    if (previousQuit)
        previousQuit();
}
#endif

NET_SESSION *lan_open(void)
{
    if (!lan_room)
    {
        const char *endpoint = "https://xport-net.xproger.workers.dev";
#ifdef _DEBUG
        const char *test = getenv("NFS4_TEST_DIRECTORY");
        if (test && !strncmp(test, "http://127.0.0.1:", 17))
            endpoint = test;
#endif
#if AP_WEB
        web_history(remembered, sizeof(remembered), 0);
#else
        FILE *f = history("rb");
        if (f)
        {
            if (fread(remembered, 1, sizeof(remembered), f) != sizeof(remembered))
                memset(remembered, 0, sizeof(remembered));
            fclose(f);
        }
#endif
        for (uint32 i = 0; i < 12; ++i)
            remembered[i].name[16] = 0;
#if defined(_WIN32)
        local = net_session_open(&config, "lan");
#endif
        online = net_session_open(&config, endpoint);
        lan_room = local ? local : online;
        if (lan_room)
        {
            net_session_waiting_room(local);
            net_session_waiting_room(online);
#if defined(_WIN32)
            previousQuit = xport_set_quit_handoff(quit_lan);
#endif
        }
    }
    return lan_room;
}

sint32 lan_active(void)
{
    return lan_room && net_session_view(lan_room)->admitted;
}

void lan_close(void)
{
    if (lan_room)
    {
#if defined(_WIN32)
        xport_set_quit_handoff(previousQuit);
#endif
        net_session_leave(lan_room);
        net_session_poll(lan_room);
        if (local)
            net_session_close(local);
        if (online)
            net_session_close(online);
        lan_room = local = online = alternate = NULL;
        listedCount = 0;
        joining[0] = 0;
        memset(roomPassword, 0, sizeof(roomPassword));
    }
    deadline = retryAt = sampleAt = 0;
    directPeers = relayPeers = 0;
    ending = lan_match = lan_count = lan_grid = 0;
}

void lan_poll(void)
{
    if (!lan_room)
        return;
    net_session_poll(lan_room);
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (!v->admitted)
    {
        NET_SESSION *other = lan_room == local ? online : local;
        if (other)
            net_session_poll(other);
        browse();
        return;
    }
    retryAt = 0;
    sample_routes(v);
    listedCount = 0;
    joining[0] = 0;
    memset(roomPassword, 0, sizeof(roomPassword));
    if (!v->room.directory.playing || v->match != ending)
        ending = 0;
    if (ending && !v->busy && v->token == v->room.directory.host)
        net_session_end_commands(lan_room, ending);
}

// only the roster present at start gets a car, even on reconnect
sint32 lan_freeze(void)
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    uint32 count = 0, local = LAN_GRID;
    if (!v->match || !v->room.directory.playing || ending)
        return 0;
    for (uint32 slot = 0; slot < NET_SESSION_CAPACITY; ++slot)
        for (uint32 i = 0; i < v->player_count; ++i)
        {
            const NET_SESSION_PLAYER *p = v->players + i;
            if (p->slot != slot)
                continue;
            if (count >= LAN_GRID)
                return 0;
            if (p->token == v->token)
                local = count;
            lan_drivers[count++] = *p;
        }
    if (local >= count)
        return 0;
    lan_local = local;
    lan_count = count;
    lan_match = v->match;
    lan_seed = v->seed;
    lan_grid = v->room.settings.fill_bots ? v->room.settings.maximum : count;
    if (lan_grid > LAN_GRID || lan_grid < count)
        lan_grid = count;
    if ((v->room.settings.score_limit & 1) && lan_grid > 4 && count <= 4)
        lan_grid = 4;
    return 1;
}

void lan_end(void)
{
    if (lan_active() && net_session_view(lan_room)->token == net_session_view(lan_room)->room.directory.host)
        ending = lan_match;
    lan_match = 0;
    lan_poll();
}

sint32 lan_start(void)
{
    lan_shortcut = getenv("NFS4_HOST");
    lan_create = lan_shortcut && *lan_shortcut;
    if (!lan_create)
        lan_shortcut = getenv("NFS4_JOIN");
    if (lan_shortcut && (!*lan_shortcut || strlen(lan_shortcut) > NET_SESSION_TEXT_LIMIT || lan_shortcut[strspn(lan_shortcut, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789 ")]))
        lan_shortcut = NULL;
    return 1;
}
#endif
