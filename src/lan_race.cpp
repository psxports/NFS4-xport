#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "lan.h"
#if USE_NET
#include "game/common/carobj.h"
#include "game/common/cars.h"
#include "game/common/sim.h"
#include "game/common/fastrand.h"
#include "game/common/gmesetup.h"
#include "game/common/simqueue.h"

// each driver owns its local car, the host owns bots and relays complete poses
struct LanPose
{
    coorddef position, velocity;
    matrixtdef rotation;
    sint32 speed, lap, progress, lapTime;
    uint32 sequence;
};
// encode the 19 native words without rounding, the envelope carries the serial
enum { PoseWords = offsetof(LanPose, sequence) / 4, MaxParts = 15 };
static LanPose poses[LAN_GRID], previous;
static uint8 pending[LAN_GRID][MaxParts * 8];
static uint32 expected[LAN_GRID];
static uint64 fullAt;
static bool urgent;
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
    uint32 resume[LAN_GRID], held[LAN_GRID];
    LanPose cars[LAN_GRID];
    RaceProgress progress[LAN_GRID];
};
static uint32 epoch, generation[LAN_GRID], accepted[LAN_GRID];
static uint64 sentAt, lastStateAt, requestAt, recoveryStarted;
static uint32 resume[LAN_GRID], requested, requestSerial;
static bool recovering;
static const uint32 RequestState = 0xffffffffu;

static void ResetControls();
static void ResetStream()
{
    ResetControls();
    memset(&previous, 0, sizeof(previous));
    fullAt = 0;
    urgent = true;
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

// low nibble 15 is never a pose part
struct ControlChange
{
    uint32 id, buttons, axes;
};

struct ControlQueue
{
    ControlChange changes[64];
    uint32 head, count;

    void Push(const ControlChange &change)
    {
        if (count == 64)
        {
            // a stalled peer must not resume with a stuck button
            head = count = 0;
        }
        changes[(head + count++) & 63] = change;
    }

    void Pop()
    {
        head = (head + 1) & 63;
        --count;
    }
};

static ControlQueue outgoing[LAN_GRID], incoming[LAN_GRID];
static ControlChange controls[LAN_GRID];
enum { NetworkHz = 10, SimulationHz = 64 };
static uint32 lastInput[LAN_GRID], inputSerial, phase;

static void ResetControls()
{
    memset(outgoing, 0, sizeof(outgoing));
    memset(incoming, 0, sizeof(incoming));
    memset(controls, 0, sizeof(controls));
    memset(lastInput, 0, sizeof(lastInput));
}

static void FlushControls(uint32 i)
{
    ControlQueue &queue = outgoing[i];
    while (queue.count)
    {
        const ControlChange &change = queue.changes[queue.head];
        if (net_session_command_send(lan_room, lan_drivers[i].token, lan_match,
            change.id, change.buttons, change.axes) != NET_OK)
            break;
        queue.Pop();
    }
}

static void Forward(const ControlChange &change, uint32 origin, uint32 owner)
{
    for (uint32 i = 0; i < lan_count; ++i)
    {
        if (i == origin || i == lan_local || retired[i] ||
            (lan_drivers[lan_local].token != owner && lan_drivers[i].token != owner))
            continue;
        outgoing[i].Push(change);
        FlushControls(i);
    }
}

static void ReceiveControl(uint32 token, const ControlChange &change, uint32 owner)
{
    uint32 i = (change.id >> 4) & 7, serial = change.id >> 7;
    bool host = lan_drivers[lan_local].token == owner;
    if (i >= lan_count || i == lan_local || retired[i] || serial <= lastInput[i] ||
        token != (host ? lan_drivers[i].token : owner) ||
        net_session_connection(lan_room, lan_drivers[i].token) != generation[i])
        return;
    lastInput[i] = serial;
    incoming[i].Push(change);
    if (host)
        Forward(change, i, owner);
}

static void StepControls(uint32 owner, bool periodic)
{
    Input::tResults input;
    SimQueue::GetCurrentInput(0, &input);
    uint32 buttons = xport_input_read(0) & 0xffff & ~(PADstart | PADselect);
    // sample digital bindings between the game's 32 Hz input updates
    if (!Input::gMode[0])
    {
        uint32 pad = ((buttons & 255) << 8) | (buttons >> 8);
        const sint32 *binding = Input::gHandler + 2;
        uint8 digital[6];
        for (uint32 i = 0; i < 6; ++i)
            digital[i] = (pad & (binding[i] >> 8)) ? 255 : 0;
        if ((binding[0] & 255) == 2 && (binding[1] & 255) == 2)
            input.steering = (char)((digital[1] - digital[0]) / 2);
        if ((binding[2] & 255) == 2)
            input.gas = digital[2];
        if ((binding[3] & 255) == 2)
            input.brake = digital[3];
        for (uint32 i = 0; i < 2; ++i)
            if ((binding[i + 4] & 255) == 2)
                input.flags = (uint8)((input.flags & ~(1u << i)) | (digital[i + 4] & (1u << i)));
    }
    uint32 axes = (uint8)input.steering | ((uint32)input.gas << 8) | ((uint32)input.brake << 16) | ((uint32)input.flags << 24);
    ControlChange &local = controls[lan_local];
    if (buttons != local.buttons || ((axes ^ local.axes) >> 24) || (periodic && axes != local.axes))
    {
        local.id = (++inputSerial << 7) | (lan_local << 4) | 15;
        local.buttons = buttons;
        local.axes = axes;
        Forward(local, lan_local, owner);
    }
    for (uint32 i = 0; i < lan_count; ++i)
    {
        if (i == lan_local || retired[i])
            continue;
        FlushControls(i);
        ControlQueue &queue = incoming[i];
        if (queue.count)
        {
            controls[i] = queue.changes[queue.head];
            queue.Pop();
        }
        Car::tObj *car = Driver(i);
        if (!car || !controls[i].id)
            continue;
        // remote cars retain local physics between authoritative poses
        uint32 value = controls[i].axes;
        car->control.desiredGasLevel = (value >> 8) & 0xf8;
        car->control.desiredBrakeLevel = (value >> 16) & 0xf8;
        sint32 steer = ((sint8)value / 4) * 4;
        car->control.desiredSteering = GameSetup::gData.mirrorTrack == 1 ? -steer : steer;
        car->control.handBrake = (value >> 24) & 1;
        car->control.horn = (value >> 25) & 1;
    }
}

static void Put(uint8 *buffer, uint32 &at, uint32 value)
{
    while (value >= 128)
    {
        buffer[at++] = (uint8)(value | 128);
        value >>= 7;
    }
    buffer[at++] = (uint8)value;
}

static bool Get(const uint8 *buffer, uint32 size, uint32 &at, uint32 &value)
{
    value = 0;
    for (uint32 shift = 0; shift <= 28 && at < size; shift += 7)
    {
        uint32 byte = buffer[at++];
        if (shift == 28 && byte > 15)
            return false;
        value |= (byte & 127) << shift;
        if (byte < 128)
            return true;
    }
    return false;
}

// keep the exact revisions referenced by acknowledgements, including the promotion backup
enum { History = 32, WorldWords = sizeof(RaceCheckpoint) / sizeof(uint32) };
static RaceCheckpoint worlds[History];

static uint32 WorldBase()
{
    if (urgent || tick % NetworkHz == 1)
        return 0;
    uint32 base = 0;
    for (uint32 i = 0; i < lan_count; ++i)
    {
        if (i == lan_local || retired[i])
            continue;
        uint32 ack = net_session_checkpoint_ack(lan_room, lan_drivers[i].token, lan_match);
        if (!ack || ack >= tick || tick - ack >= History || (base && ack != base))
            return 0;
        base = ack;
    }
    return base && worlds[base % History].step == base ? base : 0;
}

static void PublishWorld(const RaceCheckpoint &state)
{
    uint32 base = WorldBase();
    uint32 current[WorldWords], before[WorldWords] = {0};
    memcpy(current, &state, sizeof(current));
    if (base)
        memcpy(before, &worlds[base % History], sizeof(before));
    uint8 bytes[5 + WorldWords * 5 + ((WorldWords + 31) / 32) * 5];
    uint32 at = 0;
    Put(bytes, at, base);
    for (uint32 start = 0; start < WorldWords; start += 32)
    {
        uint32 mask = 0;
        for (uint32 i = start; i < WorldWords && i < start + 32; ++i)
        {
            if (current[i] != before[i])
                mask |= 1u << (i - start);
        }
        Put(bytes, at, mask);
        for (uint32 i = start; mask; ++i, mask >>= 1)
        {
            if (mask & 1)
            {
                uint32 delta = current[i] - before[i];
                Put(bytes, at, (delta << 1) ^ (0u - (delta >> 31)));
            }
        }
    }
    urgent = net_session_state_publish(lan_room, lan_match, tick, bytes, at) != NET_OK;
    if (!urgent)
        worlds[tick % History] = state;
}

static bool ReadWorld(const NET_SESSION_STATE &data, RaceCheckpoint &state)
{
    uint32 at = 0, base, words[WorldWords] = {0};
    if (!Get(data.data, data.size, at, base))
        return false;
    if (base)
    {
        const RaceCheckpoint &old = worlds[base % History];
        if (recovering || base >= data.tick || data.tick - base >= History ||
            old.step != base || old.match != lan_match || old.epoch != epoch)
            return false;
        memcpy(words, &old, sizeof(words));
    }
    for (uint32 start = 0; start < WorldWords; start += 32)
    {
        uint32 mask;
        if (!Get(data.data, data.size, at, mask))
            return false;
        for (uint32 i = start; mask; ++i, mask >>= 1)
        {
            if (mask & 1)
            {
                uint32 delta;
                if (i >= WorldWords || !Get(data.data, data.size, at, delta))
                    return false;
                words[i] += (delta >> 1) ^ (0u - (delta & 1));
            }
        }
    }
    if (at != data.size)
        return false;
    memcpy(&state, words, sizeof(state));
    return true;
}

static void SendPose(uint32 host, uint64 now)
{
    const LanPose &pose = poses[lan_local];
    if (!Valid(pose))
        return;
    bool full = !previous.sequence || now >= fullAt;
    uint32 before[PoseWords] = {0}, current[PoseWords];
    if (!full)
        memcpy(before, &previous, sizeof(before));
    memcpy(current, &pose, sizeof(current));
    uint32 mask = 0;
    for (uint32 i = 0; i < PoseWords; ++i)
    {
        if (before[i] != current[i])
            mask |= 1u << i;
    }
    if (!full && !mask)
        return;

    uint8 bytes[MaxParts * 8] = {0};
    uint32 at = 0;
    Put(bytes, at, full ? 0 : previous.sequence);
    Put(bytes, at, mask);
    for (uint32 i = 0; i < PoseWords; ++i)
    {
        if (mask & (1u << i))
        {
            uint32 delta = current[i] - before[i];
            Put(bytes, at, (delta << 1) ^ (0u - (delta >> 31)));
        }
    }
    uint32 count = (at + 7) / 8;
    for (uint32 part = 0; part < count; ++part)
    {
        uint32 words[2];
        memcpy(words, bytes + part * 8, 8);
        uint32 id = (tick << 8) | (count << 4) | part;
        if (net_session_command_send(lan_room, host, lan_match, id, words[0], words[1]) != NET_OK)
        {
            previous.sequence = 0;
            return;
        }
    }
    previous = pose;
    if (full)
        fullAt = now + FIELD_RATE;
}

static void DecodePose(uint32 slot, uint32 sequence, uint32 size)
{
    const uint8 *bytes = pending[slot];
    uint32 at = 0, base, mask, words[PoseWords] = {0};
    if (!Get(bytes, size, at, base) || (base && base != accepted[slot]) ||
        !Get(bytes, size, at, mask) || (mask >> PoseWords))
        return;
    if (base)
        memcpy(words, &poses[slot], sizeof(words));
    for (uint32 i = 0; i < PoseWords; ++i)
    {
        if (mask & (1u << i))
        {
            uint32 delta;
            if (!Get(bytes, size, at, delta))
                return;
            words[i] += (delta >> 1) ^ (0u - (delta & 1));
        }
    }
    LanPose pose;
    memcpy(&pose, words, sizeof(words));
    pose.sequence = sequence;
    if (Valid(pose) && size - at < 8)
    {
        poses[slot] = pose;
        accepted[slot] = sequence;
    }
}

static void Receive(uint32 token, uint32 id, uint32 first, uint32 second)
{
    uint32 part = id & 15, count = (id >> 4) & 15, sequence = id >> 8;
    const NET_SESSION_VIEW *v = net_session_view(lan_room);
    if (!lan_match || v->match != lan_match || v->seed != lan_seed || v->room.directory.epoch != epoch)
        return;
    if (part == 15 && id != RequestState)
    {
        ControlChange change = {id, first, second};
        if (!recovering)
            ReceiveControl(token, change, v->room.directory.host);
        return;
    }
    if (!sequence || (part >= count && id != RequestState) || v->token != v->room.directory.host)
        return;
    for (uint32 i = 0; i < lan_count; ++i)
    {
        if (retired[i] || lan_drivers[i].token != token || i == lan_local ||
            net_session_connection(lan_room, token) != generation[i])
            continue;
        if (id == RequestState)
        {
            // the reliable request follows all pre-interruption fragments
            if (first && first >= resume[i] && second == generation[i])
            {
                resume[i] = first;
                incoming[i].count = outgoing[i].count = 0;
                urgent = true;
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
            expected[i] = count;
            received[i] = 0;
        }
        if (expected[i] != count || (received[i] & (1u << part)))
            return;
        uint8 *dest = pending[i] + part * 8;
        memcpy(dest, &first, 4);
        memcpy(dest + 4, &second, 4);
        received[i] |= 1u << part;
        if (received[i] == (1u << count) - 1)
            DecodePose(i, sequence, count * 8);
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
    phase = inputSerial = 0;
    memset(worlds, 0, sizeof(worlds));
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
    state.version = 3;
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
        state.held[i] = controls[i].axes;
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
    PublishWorld(state);
}

static bool RestoreCheckpoint(bool promotion)
{
    NET_SESSION_STATE data;
    // an elected driver can continue only from its confirmed backup
    if ((promotion && !applied) || net_session_state_read(lan_room, lan_match, &data) != NET_OK)
        return false;
    RaceCheckpoint state;
    if (!data.data || !data.size || !data.tick || (promotion ? data.tick != applied : data.tick <= applied))
        return false;
    if (promotion)
    {
        state = worlds[applied % History];
    }
    else if (!ReadWorld(data, state))
        return false;
    if (state.version != 3 || state.gameTicks < 0 || state.match != lan_match || state.seed != lan_seed || state.step != data.tick ||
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
    if (restore || promotion)
        ResetStream();
    worlds[data.tick % History] = state;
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
            if (i != lan_local)
            {
                controls[i].id = 1;
                controls[i].axes = state.held[i];
            }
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
        if (!host)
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
        // the physics scheduler runs at 128 / 2 Hz, independent of presentation
        phase += NetworkHz;
        bool periodic = phase >= SimulationHz;
        if (periodic)
            phase -= SimulationHz;
        StepControls(v->room.directory.host, periodic);
        if (!host)
            RestoreCheckpoint(false);
        if ((!urgent && !periodic) || (host && net_session_handoff_wait(lan_room, now)))
            return;
        sentAt = now;
        // one reliable pose stream and confirmed world revisions, no dummy pad samples
        if (!host)
            urgent = false;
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
            SendPose(v->room.directory.host, now);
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
