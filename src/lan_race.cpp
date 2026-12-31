#include <stdio.h>
#include <string.h>
#include "lan.h"
#if USE_NET
#include "game/common/carobj.h"
#include "game/common/cars.h"
#include "game/common/sim.h"
#include "game/common/fastrand.h"

// each driver owns its local car, the host owns bots and relays complete poses
struct LanPose
{
    coorddef position, velocity;
    matrixtdef rotation;
    sint32 speed, lap, progress, lapTime;
    uint32 sequence;
};
enum { Parts = sizeof(LanPose) / 8 };
static LanPose poses[LAN_GRID], pending[LAN_GRID];
// the input serial stays local, applied tracks the authority's world tick
static uint32 received[LAN_GRID], assembling[LAN_GRID], tick, applied;
struct RaceProgress
{
    coorddef angularVelocity;
    sint32 times[4], topSpeeds[4], damage[10];
    sint32 warnings, fines, arrests, crashes;
};

struct RaceCheckpoint
{
    uint32 version, epoch, match, seed, step, count, grid, retiredMask;
    uint32 token[LAN_GRID], generation[LAN_GRID];
    sint32 gameTicks;
    uint32 randomSeed, randomValue, randomTemp, randomCalls;
    uint32 resume[LAN_GRID];
    LanPose cars[LAN_GRID];
    RaceProgress progress[LAN_GRID];
};
static uint32 epoch, generation[LAN_GRID], accepted[LAN_GRID];
static uint64 sentAt, lastStateAt, requestAt, recoveryStarted;
static uint32 resume[LAN_GRID], requested, requestSerial;
static bool recovering;
static const uint32 RequestState = 0xffffffffu;

static void ResetStream()
{
    memset(pending, 0, sizeof(pending));
    memset(assembling, 0, sizeof(assembling));
    memset(received, 0, sizeof(received));
    memset(accepted, 0, sizeof(accepted));
    memset(resume, 0, sizeof(resume));
    recovering = false;
    recoveryStarted = 0;
    requested = 0;
    requestAt = 0;
    lastStateAt = xport_frame();
}

static bool retired[LAN_GRID];

static Car::tObj *Driver(uint32 slot)
{
    uint32 index = slot == lan_local ? 0 : slot < lan_local ? slot + 1 : slot;
    return index < (uint32)Cars::gNumRaceCars ? Cars::gRaceCarList[index] : 0;
}

static bool Valid(const LanPose &pose)
{
    if (!pose.sequence || pose.lap < -1 || pose.lap > 6 || pose.speed < 0 || pose.speed > 0x4000000)
        return false;
    for (uint32 i = 0; i < 9; ++i)
        if (pose.rotation.m[i] < -131072 || pose.rotation.m[i] > 131072)
            return false;
    return true;
}

static void Receive(uint32 token, uint32 id, uint32 first, uint32 second)
{
    uint32 part = id & 15, sequence = id >> 4;
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (!sequence || (part >= Parts && id != RequestState) || v->token != v->room.directory.host || v->match != lan_match ||
        v->seed != lan_seed || v->room.directory.epoch != epoch)
        return;
    for (uint32 i = 0; i < lan_count; ++i)
    {
        if (retired[i] || lan_drivers[i].token != token || i == lan_local ||
            net_session_connection(lan_room, token) != generation[i])
            continue;
        if (id == RequestState)
        {
            // the reliable request follows all pre-interruption fragments
            if (first > resume[i] && second == generation[i])
            {
                resume[i] = first;
                received[i] = assembling[i] = 0;
                memset(&pending[i], 0, sizeof(pending[i]));
            }
            return;
        }
        if (sequence <= accepted[i] || sequence < assembling[i])
            continue;
        if (assembling[i] != sequence)
        {
            assembling[i] = sequence;
            received[i] = 0;
        }
        uint8 *dest = (uint8 *)&pending[i] + part * 8;
        memcpy(dest, &first, 4);
        memcpy(dest + 4, &second, 4);
        received[i] |= 1u << part;
        if (received[i] == (1u << Parts) - 1 && pending[i].sequence == sequence && Valid(pending[i]))
        {
            accepted[i] = sequence;
            poses[i] = pending[i];
        }
    }
}

void LanBeginRace(void)
{
    tick = applied = requestSerial = 0;
    epoch = net_session_view(lan_room)->room.directory.epoch;
    ResetStream();
    sentAt = 0;
    memset(poses, 0, sizeof(poses));
    memset(retired, 0, sizeof(retired));
    net_session_command_receiver(lan_room, Receive);
    for (uint32 i = 0; i < lan_count; ++i)
    {
        generation[i] = net_session_connection(lan_room, lan_drivers[i].token);
        Car::tObj *car = Driver(i);
        if (car)
            snprintf(car->carInfo->driver, sizeof(car->carInfo->driver), "%.7s", lan_drivers[i].name);
    }
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    uint64 started = xport_frame();
    while (v->admitted && v->match == lan_match && v->room.directory.playing && !v->prepared && !xport_isquit())
    {
        net_session_loaded(lan_room, lan_match);
        xport_poll();
        lan_poll();
        if (xport_frame() - started > FIELD_RATE * 60 || (xport_input_read(0) & PADRup))
        {
            simVar.endSimGame = 1;
            return;
        }
    }
    lastStateAt = xport_frame();
    if (!v->prepared || !v->admitted || v->match != lan_match || !v->room.directory.playing)
        simVar.endSimGame = 1;
}

static void Capture(uint32 i)
{
    Car::tObj *car = Driver(i);
    if (!car)
        return;
    LanPose &pose = poses[i];
    pose.position = car->N.position;
    pose.velocity = car->N.linearVel;
    pose.rotation = car->N.orientMat;
    pose.speed = car->N.speedXZ;
    pose.lap = car->stats.lap;
    pose.progress = car->stats.sliceTotal;
    pose.lapTime = car->stats.lapTime;
    pose.sequence = tick;
}

static void ApplyPoses(bool host, bool restoreLocal = false)
{
    for (uint32 i = 0; i < lan_grid; ++i)
    {
        if ((!restoreLocal && i == lan_local) || (host && retired[i]) || !Valid(poses[i]))
            continue;
        Car::tObj *car = Driver(i);
        if (!car)
            continue;
        const LanPose &pose = poses[i];
        car->N.position = pose.position;
        car->N.linearVel = pose.velocity;
        car->N.orientMat = pose.rotation;
        car->N.speedXZ = pose.speed;
        car->stats.lap = pose.lap;
        car->stats.sliceTotal = pose.progress;
        car->stats.lapTime = pose.lapTime;
    }
}

static void PublishCheckpoint()
{
    RaceCheckpoint state = {0};
    state.version = 2;
    state.gameTicks = simGlobal.gameTicks;
    state.randomSeed = randSeed;
    state.randomValue = fastRandom;
    state.randomTemp = randtemp;
    state.randomCalls = numRandCalls;
    state.epoch = epoch;
    state.match = lan_match;
    state.seed = lan_seed;
    state.step = tick;
    state.count = lan_count;
    state.grid = lan_grid;
    for (uint32 i = 0; i < lan_grid; ++i)
    {
        if (i < lan_count)
        {
            state.token[i] = lan_drivers[i].token;
            state.generation[i] = generation[i];
        }
        if (retired[i])
            state.retiredMask |= 1u << i;
        Car::tObj *car = Driver(i);
        if (!car || !Valid(poses[i]))
            return;
        state.cars[i] = poses[i];
        state.resume[i] = resume[i];
        RaceProgress &progress = state.progress[i];
        progress.angularVelocity = car->N.angularVel;
        memcpy(progress.damage, car->N.damage, sizeof(progress.damage));
        memcpy(progress.times, car->stats.time, sizeof(progress.times));
        memcpy(progress.topSpeeds, car->stats.topSpeed, sizeof(progress.topSpeeds));
        progress.warnings = car->stats.numWarnings;
        progress.fines = car->stats.numFines;
        progress.arrests = car->stats.numArrests;
        progress.crashes = car->stats.fatalCrashes;
    }
    net_session_state_publish(lan_room, lan_match, tick, (const uint8 *)&state, sizeof(state));
}

static bool RestoreCheckpoint(bool promotion)
{
    NET_SESSION_STATE data;
    // an elected driver can continue only from its confirmed backup
    if ((promotion && !applied) || net_session_state_read(lan_room, lan_match, &data) != NET_OK)
        return false;
    RaceCheckpoint state;
    if (!data.data || data.size != sizeof(state) || !data.tick || (promotion ? data.tick != applied : data.tick <= applied))
        return false;
    memcpy(&state, data.data, sizeof(state));
    if (state.version != 2 || state.gameTicks < 0 || state.match != lan_match || state.seed != lan_seed || state.step != data.tick ||
        state.epoch != epoch || state.count != lan_count || state.grid != lan_grid || (state.retiredMask >> lan_grid))
        return false;
    for (uint32 i = 0; i < lan_grid; ++i)
    {
        if (i < lan_count && (state.token[i] != lan_drivers[i].token || state.generation[i] != generation[i]))
            return false;
        if (!Driver(i) || !Valid(state.cars[i]))
            return false;
    }
    bool restore = recovering && !promotion;
    if (restore && (!requested || state.resume[lan_local] != requested || (state.retiredMask & (1u << lan_local))))
        return false;

    // validate the entire grid before replacing any live car
    if (restore || promotion)
    {
        randSeed = state.randomSeed;
        fastRandom = state.randomValue;
        randtemp = state.randomTemp;
        numRandCalls = state.randomCalls;
        simGlobal.gameTicks = state.gameTicks;
    }
    if (restore)
        ResetStream();
    for (uint32 i = 0; i < lan_grid; ++i)
    {
        if (restore || i != lan_local)
            poses[i] = state.cars[i];
        retired[i] = (state.retiredMask & (1u << i)) != 0;
        if (restore || (promotion && i != lan_local))
        {
            Car::tObj *car = Driver(i);
            const RaceProgress &progress = state.progress[i];
            car->N.angularVel = progress.angularVelocity;
            memcpy(car->N.damage, progress.damage, sizeof(progress.damage));
            memcpy(car->stats.time, progress.times, sizeof(progress.times));
            memcpy(car->stats.topSpeed, progress.topSpeeds, sizeof(progress.topSpeeds));
            car->stats.numWarnings = progress.warnings;
            car->stats.numFines = progress.fines;
            car->stats.numArrests = progress.arrests;
            car->stats.fatalCrashes = progress.crashes;
            car->control.event = car->control.queuedEvent = car->control.abort = 0;
            car->control.horn = 0;
        }
    }
    ApplyPoses(false, restore);
    lastStateAt = xport_frame();
    applied = data.tick;
    net_session_state_applied(lan_room, applied);
    return true;
}

void LanSync(bool publish)
{
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (!v->admitted || !v->room.directory.playing || v->match != lan_match || v->seed != lan_seed)
    {
        simVar.endSimGame = 1;
        return;
    }
    bool host = v->token == v->room.directory.host;
    if (v->room.directory.epoch != epoch)
    {
        // xport resets each command stream and retains the promoted peer's last applied checkpoint
        if (v->room.directory.epoch < epoch || (host && !RestoreCheckpoint(true)))
        {
            simVar.endSimGame = 1;
            return;
        }
        tick = host ? applied : 0;
        applied = 0;
        epoch = v->room.directory.epoch;
        ResetStream();
        recovering = !host;
        if (recovering)
            recoveryStarted = xport_frame();
    }
    if (publish)
    {
        uint64 now = xport_frame();
        // only a surviving roster slot can recover, new admissions stay in the lobby
        if (!host)
        {
            bool connected = net_session_host_connected(lan_room) != 0;
            uint64 grace = applied ? FIELD_RATE : 3 * FIELD_RATE;
            if (!recovering && (!connected || now - lastStateAt >= grace))
            {
                recovering = true;
                recoveryStarted = now;
            }
            if (recovering && now - recoveryStarted >= 15 * FIELD_RATE)
            {
                simVar.endSimGame = 1;
                return;
            }
            if (!connected)
            {
                requested = 0;
                requestAt = 0;
                return;
            }
            if (recovering)
            {
                if (!requested)
                    requested = ++requestSerial;
                if (now >= requestAt)
                {
                    if (net_session_command_send(lan_room, v->room.directory.host, lan_match,
                        RequestState, requested, generation[lan_local]) == NET_OK)
                        requestAt = now + FIELD_RATE / 2;
                    else
                        requestAt = now + 2;
                }
                RestoreCheckpoint(false);
                return;
            }
        }
        if (now - sentAt < 2 || (host && net_session_handoff_wait(lan_room, now)))
            return;
        sentAt = now;
        NET_SESSION_FRAME frame;
        NET_SESSION_INPUT input = {0, 0, 0x80808080u, 2};
        if (net_session_step(lan_room, lan_match, tick + 1, &input, &frame) != NET_OK)
            return;
        ++tick;
        Capture(lan_local);
        if (host)
        {
            for (uint32 i = 0; i < lan_grid; ++i)
            {
                if (i == lan_local)
                    continue;
                bool connected = false;
                for (uint32 j = 0; i < lan_count && j < v->player_count; ++j)
                    if (v->players[j].token == lan_drivers[i].token && v->players[j].slot == lan_drivers[i].slot &&
                        net_session_connection(lan_room, lan_drivers[i].token) == generation[i])
                        connected = true;
                if (!connected)
                    retired[i] = true;
                if (retired[i] || !poses[i].sequence)
                    Capture(i);
            }
            PublishCheckpoint();
        }
        else
        {
            for (uint32 part = 0; part < Parts; ++part)
            {
                uint32 words[2];
                memcpy(words, (const uint8 *)&poses[lan_local] + part * 8, 8);
                net_session_command_send(lan_room, v->room.directory.host, lan_match, (tick << 4) | part, words[0], words[1]);
            }
            RestoreCheckpoint(false);
        }
        return;
    }
    ApplyPoses(host);
}

void LanEndRace(void)
{
    net_session_command_receiver(lan_room, 0);
    lan_end();
}
#endif
