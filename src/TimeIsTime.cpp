/*
 * Azerothcore Module:     TimeIsTime
 * Author:                 Nathan Handley, Dunjeon
 * Contributing Author(s): lasyan3, vratam @ RegWorks
 * Version:                20250608
 * License:                GNU Affero General Public License v3.0.
 */

#include "ScriptMgr.h"
#include "Player.h"
#include "Config.h"
#include "Chat.h"
#include "GameEventMgr.h"
#include "GameTime.h"
#include "Log.h"
#include "Opcodes.h"
#include "StringConvert.h"
#include "Timer.h"
#include "Tokenize.h"
#include "World.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <algorithm>
#include <cmath>
#include <ctime>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// Config values, written only from OnBeforeConfigLoad. Some of these are read from map threads --
// the per-player clock below is polled from Player::Update -- so the write has to be confined to a
// point where those threads are parked, and it is: a config reload is only ever reached from the
// world thread, either through UpdateSessions (before the map pool is dispatched) or through
// ProcessCliCommands (after MapUpdater::wait has joined it). See TimeIsTimeOnWorldThread.
static bool   stimeistime_enable,
              stimeistime_announce,
              stimeistime_realign_date;
static float  stimeistime_speed_rate,
              stimeistime_hour_offset,
              stimeistime_realign_lookahead;
static uint32 stimeistime_time_start;

// Map ids that keep the standard 24 hour clock instead of the accelerated one.
static std::unordered_set<uint32> stimeistime_standard_time_maps;

// game_event ids whose recurrence follows the accelerated clock instead of real time.
static std::unordered_set<uint32> stimeistime_accelerated_events;

// A game event the module has taken over from the core's scheduler.
//
// The obvious implementation -- divide game_event.occurence and .length by the speed rate and let
// the core schedule as usual -- cannot work, because both columns are whole minutes. At a speed
// rate of 600 a daily event needs a 2.4 minute cycle, which rounds to 2 and slides a full cycle
// against the in-game clock every twelve minutes; a 960 minute length alongside it rounds to 2 as
// well, which equals the occurrence and leaves the event permanently on. So the database schedule
// is left exactly as loaded and re-evaluated here, in seconds, against the accelerated clock.
struct TimeIsTimeManagedEvent
{
    int64  start;           // event start as local wall-clock seconds, for the recurrence phase
    time_t realStart;       // event start and end as loaded, for the real-time validity span
    time_t realEnd;
    int64  period;          // accelerated seconds between occurrences
    int64  length;          // accelerated seconds the event stays up
    GameEventState state;   // state the event held before the module took it over
};

static std::unordered_map<uint32, TimeIsTimeManagedEvent> stimeistime_managed_events;

// ms accumulator throttling the poll that flips the taken-over events, and the interval it is
// throttled to. The interval is derived from the speed rate so the poll always lands within about
// a game minute of a window boundary: at a rate of 600 a real second is ten game minutes, which
// would otherwise be visible slop against the clock on screen.
static uint32 stimeistime_event_timer = 0;
static uint32 stimeistime_event_interval = 1000;

static constexpr uint32 TIMEISTIME_EVENT_MIN_INTERVAL = 100;
static constexpr uint32 TIMEISTIME_EVENT_MAX_INTERVAL = 1000;

// Key used to hang the per-player accelerated clock off Player::CustomData.
static char const* const TIMEISTIME_CLOCK_KEY = "TimeIsTimeClock";

// How often (ms of real time) a player's accelerated clock is polled for a day turnover.
// The packed time sent to the client only carries minute resolution, so a one second
// poll is finer than the client can represent even at the highest sane speed rates.
static constexpr uint32 TIMEISTIME_CHECK_INTERVAL = 1000;

// Tracks where a given player's client-side clock currently sits. The client ticks its
// own copy forward at the rate we hand it, so we only need the value last pushed plus
// the real time at which it was pushed to reconstruct it at any later moment.
struct TimeIsTimeClock : public DataMap::Base
{
    time_t baseClientTime = 0;  // accelerated game time last sent to the client
    time_t baseRealTime   = 0;  // real epoch second at which it was sent
    int32  lastDayIndex   = 0;  // local calendar day the client clock was last seen on
    uint32 checkTimer     = 0;  // ms accumulator throttling the day turnover poll
    bool   standardTime   = false; // client currently holds the real clock, not the accelerated one
    bool   initialized    = false;
};

// Strips leading and trailing spaces and tabs from a token.
static std::string_view TimeIsTimeTrimToken(std::string_view token)
{
    size_t first = token.find_first_not_of(" \t");
    if (first == std::string_view::npos)
        return std::string_view();
    size_t last = token.find_last_not_of(" \t");
    return token.substr(first, last - first + 1);
}

// Fills an id set from a comma delimited config string. Each token is either a single id
// ("530") or an inclusive hyphenated range ("1-400").
static void TimeIsTimeLoadIdList(std::string const& idList, char const* configName, std::unordered_set<uint32>& ids)
{
    ids.clear();

    for (std::string_view token : Acore::Tokenize(idList, ',', false))
    {
        token = TimeIsTimeTrimToken(token);
        if (token.empty())
            continue;

        size_t hyphen = token.find('-');
        if (hyphen == std::string_view::npos)
        {
            Optional<uint32> id = Acore::StringTo<uint32>(token);
            if (id)
                ids.insert(*id);
            else
                LOG_ERROR("module", "TimeIsTime: Ignoring invalid id '{}' in {}", std::string(token), configName);
            continue;
        }

        Optional<uint32> rangeFirst = Acore::StringTo<uint32>(TimeIsTimeTrimToken(token.substr(0, hyphen)));
        Optional<uint32> rangeLast  = Acore::StringTo<uint32>(TimeIsTimeTrimToken(token.substr(hyphen + 1)));
        if (!rangeFirst || !rangeLast || *rangeFirst > *rangeLast)
        {
            LOG_ERROR("module", "TimeIsTime: Ignoring invalid id range '{}' in {}", std::string(token), configName);
            continue;
        }

        // No legitimate id list is anywhere near this large; a wider range is a typo and
        // expanding it would chew through startup time and memory for nothing.
        if (uint64(*rangeLast) - uint64(*rangeFirst) >= 100000)
        {
            LOG_ERROR("module", "TimeIsTime: Ignoring implausibly large id range '{}' in {}", std::string(token), configName);
            continue;
        }

        // Bounded by equality rather than <= so a range ending at the uint32 maximum
        // cannot wrap and loop forever.
        for (uint32 id = *rangeFirst;; ++id)
        {
            ids.insert(id);
            if (id == *rangeLast)
                break;
        }
    }
}

// True when players on the passed map should see the real clock at normal speed.
static bool TimeIsTimeIsStandardTimeMap(uint32 mapId)
{
    return stimeistime_standard_time_maps.find(mapId) != stimeistime_standard_time_maps.end();
}

// Collapses a timestamp to a monotonic local-calendar day number, so day turnovers can be
// detected without mday wrapping at the end of a month or year.
static int32 TimeIsTimeLocalDayIndex(time_t when)
{
    tm local = Acore::Time::TimeBreakdown(when);
    return (local.tm_year * 1000) + local.tm_yday;
}

// The accelerated clock value a freshly connecting player should be handed.
static time_t TimeIsTimeBaseClientTime()
{
    if (stimeistime_time_start > 0)
        return time_t(stimeistime_time_start) + time_t(stimeistime_hour_offset * 3600.0f);

    time_t gameTime = GameTime::GetGameTime().count();
    time_t uptime   = GameTime::GetUptime().count();

    return (gameTime - uptime) + time_t(double(uptime) * double(stimeistime_speed_rate));
}

// Reconstructs where a player's client-side clock sits right now.
static time_t TimeIsTimeCurrentClientTime(TimeIsTimeClock const* clock, time_t realNow)
{
    return clock->baseClientTime + time_t(double(realNow - clock->baseRealTime) * double(stimeistime_speed_rate));
}

// Swaps the calendar date of an accelerated clock value for the server's real date, keeping
// the accelerated time of day untouched. The server date is sampled a configurable distance
// into the future so that a turnover landing a hair before real midnight still resolves to
// the day it is about to become rather than the one it is leaving.
static time_t TimeIsTimeRealignToServerDate(time_t clientTime, time_t realNow)
{
    time_t lookahead = time_t(stimeistime_realign_lookahead * 60.0f);
    if (lookahead < 0)
        lookahead = 0;

    tm client = Acore::Time::TimeBreakdown(clientTime);
    tm server = Acore::Time::TimeBreakdown(realNow + lookahead);

    client.tm_year  = server.tm_year;
    client.tm_mon   = server.tm_mon;
    client.tm_mday  = server.tm_mday;
    client.tm_isdst = -1;

    time_t realigned = mktime(&client);
    if (realigned == time_t(-1))
        return clientTime;

    return realigned;
}

static void TimeIsTimeSendTimeSpeed(Player* player, time_t clientTime, float speedRate)
{
    WorldPacket data(SMSG_LOGIN_SETTIMESPEED, 4 + 4 + 4);
    data.AppendPackedTime(clientTime);
    data << float(0.01666667f) * speedRate;
    data << uint32(0);

    player->GetSession()->SendPacket(&data);
}

// Pushes whichever clock the player's current map calls for, skipping the send when the
// client already holds a clock of that mode. The client free-runs the last clock and rate
// it was handed, so this only needs to fire when the mode actually flips.
static void TimeIsTimeApplyMapTime(Player* player)
{
    TimeIsTimeClock* clock = player->CustomData.GetDefault<TimeIsTimeClock>(TIMEISTIME_CLOCK_KEY);

    bool standard = TimeIsTimeIsStandardTimeMap(player->GetMapId());
    if (clock->initialized && clock->standardTime == standard)
        return;

    time_t real_now = GameTime::GetGameTime().count();
    time_t client_time;
    float  speed_rate;

    if (standard)
    {
        client_time = real_now;
        speed_rate  = 1.0f;
    }
    else
    {
        client_time = TimeIsTimeBaseClientTime();
        if (stimeistime_realign_date)
            client_time = TimeIsTimeRealignToServerDate(client_time, real_now);
        speed_rate = stimeistime_speed_rate;
    }

    TimeIsTimeSendTimeSpeed(player, client_time, speed_rate);

    clock->baseClientTime = client_time;
    clock->baseRealTime   = real_now;
    clock->lastDayIndex   = TimeIsTimeLocalDayIndex(client_time);
    clock->checkTimer     = 0;
    clock->standardTime   = standard;
    clock->initialized    = true;
}

// Days from the Unix epoch to a civil (proleptic Gregorian) date -- Howard Hinnant's
// days_from_civil. Used instead of timegm, which the two supported platforms spell differently.
static int64 TimeIsTimeDaysFromCivil(int32 year, int32 month, int32 day)
{
    year -= month <= 2;

    int64 const era        = (year >= 0 ? year : year - 399) / 400;
    int64 const yearOfEra  = year - era * 400;                                          // [0, 399]
    int64 const dayOfYear  = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;  // [0, 365]
    int64 const dayOfEra   = yearOfEra * 365 + yearOfEra / 4 - yearOfEra / 100 + dayOfYear;

    return era * 146097 + dayOfEra - 719468;
}

// An instant flattened to local wall-clock seconds: its local calendar date as a day count times
// 86400, plus its local time of day. Subtracting two of these gives the wall-clock distance
// between them with no daylight saving step in the middle, which matters because a game event's
// start stamp is a wall-clock hour ("day begins at 05:00") recorded years in the past, quite
// possibly on the other side of a DST boundary from today.
static int64 TimeIsTimeLocalSeconds(time_t when)
{
    tm local = Acore::Time::TimeBreakdown(when);

    return TimeIsTimeDaysFromCivil(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday) * int64(DAY)
           + int64(local.tm_hour) * HOUR + int64(local.tm_min) * MINUTE + int64(local.tm_sec);
}

// Remainder that stays positive, so an event whose start predates the epoch still lands on the
// right phase rather than on a negative one that compares below every length.
static int64 TimeIsTimeFloorMod(int64 value, int64 divisor)
{
    int64 remainder = value % divisor;
    return remainder < 0 ? remainder + divisor : remainder;
}

// The accelerated clock as the server as a whole sees it. This mirrors TimeIsTimeBaseClientTime,
// except that the TimeStart form is anchored to server startup rather than to a login: that form
// restarts the clock for each player as they connect, and a game event has to pick one timeline
// for everybody, so it uses the one a player connecting at startup would have been given.
static time_t TimeIsTimeServerAcceleratedTime(time_t realNow)
{
    time_t const anchorReal  = realNow - GameTime::GetUptime().count();
    time_t const anchorValue = stimeistime_time_start > 0
        ? time_t(stimeistime_time_start) + time_t(stimeistime_hour_offset * 3600.0f)
        : anchorReal;

    return anchorValue + time_t(double(realNow - anchorReal) * double(stimeistime_speed_rate));
}

// Where the clock players are actually looking at sits, in local wall-clock seconds. With
// RealignDate on, their client keeps the server's real date and only the time of day races, so the
// date has to come from real time here too -- otherwise the events would follow a calendar that
// runs years ahead of the one on screen.
static int64 TimeIsTimeAcceleratedLocalSeconds(time_t realNow)
{
    int64 const accelerated = TimeIsTimeLocalSeconds(TimeIsTimeServerAcceleratedTime(realNow));
    if (!stimeistime_realign_date)
        return accelerated;

    int64 const real = TimeIsTimeLocalSeconds(realNow);
    return (real - TimeIsTimeFloorMod(real, DAY)) + TimeIsTimeFloorMod(accelerated, DAY);
}

// The world thread, recorded on the way through OnStartup.
static std::thread::id stimeistime_world_thread;

// Guards everything below that touches game event state.
//
// Taking an event over, and starting or stopping one, reaches into containers the map threads read
// continuously: GameEventMgr's active event set, and -- through GameEventSpawn and
// GameEventUnspawn inside StartEvent/StopEvent -- the creature and gameobject lists of live maps.
// None of that is synchronised, so it is only safe while the map threads are parked.
//
// They are. World::Update drives its map pool through MapMgr::Update, which ends in
// MapUpdater::wait(), a barrier that blocks until every scheduled map update has finished. Only
// after that does it reach the game event update and, later still, the world script hook this
// module polls from -- the same window the core mutates game events in. Config reloads land in the
// same window from the other side: `.reload config` arrives as CMSG_MESSAGECHAT, which is marked
// PROCESS_THREADUNSAFE and so is refused by MapSessionFilter and handled in UpdateSessions before
// the map pool is dispatched, and the SOAP path queues through World::QueueCliCommand into
// ProcessCliCommands after the barrier.
//
// That is an invariant of the core's update order rather than anything this module can enforce, so
// check it instead of trusting it: a caller arriving from a map thread would otherwise corrupt
// those containers underneath it, and silently.
static bool TimeIsTimeOnWorldThread(char const* context)
{
    if (std::this_thread::get_id() == stimeistime_world_thread)
        return true;

    LOG_ERROR("module", "TimeIsTime: {} was reached from outside the world thread and was skipped. Game events may only be changed while the map update threads are parked.", context);
    return false;
}

// Hands every taken-over event back to the core's scheduler.
static void TimeIsTimeReleaseGameEvents()
{
    if (stimeistime_managed_events.empty())
        return;

    GameEventMgr::GameEventDataMap& events =
        const_cast<GameEventMgr::GameEventDataMap&>(sGameEventMgr->GetEventMap());

    // Start and End are put back alongside the state because a GM `.event start` on a taken-over
    // event overwrites Start, and the core has to inherit the loaded schedule, not that leftover.
    for (auto const& managedItr : stimeistime_managed_events)
    {
        if (managedItr.first >= events.size())
            continue;

        GameEventData& event = events[managedItr.first];
        event.State = managedItr.second.state;
        event.Start = managedItr.second.realStart;
        event.End   = managedItr.second.realEnd;
    }

    stimeistime_managed_events.clear();
}

// Takes the configured events away from the core's scheduler so TimeIsTimeUpdateGameEvents can
// drive them from the accelerated clock instead.
static void TimeIsTimeAcquireGameEvents()
{
    if (!TimeIsTimeOnWorldThread("A game event takeover"))
        return;

    TimeIsTimeReleaseGameEvents();

    if (!stimeistime_enable || stimeistime_accelerated_events.empty() || stimeistime_speed_rate <= 0.0f)
        return;

    // Real milliseconds that one game minute lasts, bounded so a slow rate does not leave the
    // poll dozing past a boundary and a fast one does not spin it every tick.
    stimeistime_event_timer = 0;
    stimeistime_event_interval = uint32(std::clamp<int64>(
        std::llround(60000.0 / double(stimeistime_speed_rate)),
        TIMEISTIME_EVENT_MIN_INTERVAL, TIMEISTIME_EVENT_MAX_INTERVAL));

    // The core exposes the event table read-only because nothing in it is meant to change after
    // load. Only the state field is touched here, and it is put back on release.
    GameEventMgr::GameEventDataMap& events =
        const_cast<GameEventMgr::GameEventDataMap&>(sGameEventMgr->GetEventMap());

    for (uint32 eventId : stimeistime_accelerated_events)
    {
        if (eventId == 0 || eventId >= events.size() || !events[eventId].isValid())
        {
            LOG_ERROR("module", "TimeIsTime: Game event id {} in TimeIsTime.AcceleratedGameEventIDs does not exist.", eventId);
            continue;
        }

        GameEventData& event = events[eventId];

        // World events advance through prerequisites and conditions rather than a repeating
        // window, so there is no recurrence for the accelerated clock to act on.
        if (event.State != GAMEEVENT_NORMAL || !event.Occurence || !event.Length)
        {
            LOG_ERROR("module", "TimeIsTime: Game event id {} is not a recurring event and cannot be accelerated.", eventId);
            continue;
        }

        // An event whose window has no width never runs on its own schedule; it exists to be
        // started by a script or a command. Taking it over would mean switching it off again a
        // second later, so leave it entirely alone.
        if (event.End <= event.Start)
        {
            LOG_ERROR("module", "TimeIsTime: Game event id {} is not scheduled (it is started on demand) and cannot be accelerated.", eventId);
            continue;
        }

        TimeIsTimeManagedEvent& managed = stimeistime_managed_events[eventId];
        managed.start     = TimeIsTimeLocalSeconds(event.Start);
        managed.realStart = event.Start;
        managed.realEnd   = event.End;
        managed.period    = int64(event.Occurence) * MINUTE;
        managed.length    = std::min<int64>(int64(event.Length) * MINUTE, managed.period);
        managed.state     = event.State;

        // GAMEEVENT_INTERNAL is the one state the core's scheduler leaves alone in both
        // directions: it never activates such an event itself, and -- the part that matters --
        // never deactivates one it finds running. That is what lets the poll below own the event.
        event.State = GAMEEVENT_INTERNAL;

        LOG_INFO("module", "TimeIsTime: Game event {} ('{}') now follows the accelerated clock: up for {} of every {} game minutes.",
                 eventId, event.Description, event.Length, event.Occurence);
    }
}

// Flips the taken-over events to match where the accelerated clock has reached.
static void TimeIsTimeUpdateGameEvents(uint32 diff)
{
    if (stimeistime_managed_events.empty())
        return;

    stimeistime_event_timer += diff;
    if (stimeistime_event_timer < stimeistime_event_interval)
        return;

    stimeistime_event_timer = 0;

    if (!TimeIsTimeOnWorldThread("The accelerated game event poll"))
        return;

    time_t const realNow         = GameTime::GetGameTime().count();
    int64 const  acceleratedNow  = TimeIsTimeAcceleratedLocalSeconds(realNow);

    for (auto const& managedItr : stimeistime_managed_events)
    {
        uint16 const eventId = uint16(managedItr.first);
        TimeIsTimeManagedEvent const& managed = managedItr.second;

        // The start and end stamps bound the calendar span the event is configured for at all,
        // which is a real-world span; only the recurrence inside it runs on the accelerated clock.
        bool active = managed.realStart < realNow && realNow < managed.realEnd;
        if (active)
        {
            int64 const elapsed = acceleratedNow - managed.start;
            active = elapsed >= 0 && TimeIsTimeFloorMod(elapsed, managed.period) < managed.length;
        }

        if (active == sGameEventMgr->IsActiveEvent(eventId))
            continue;

        // Both calls are made without the overwrite flag: on a GAMEEVENT_INTERNAL event that path
        // only spawns or despawns, leaving the loaded schedule in the table untouched.
        if (active)
            sGameEventMgr->StartEvent(eventId);
        else
            sGameEventMgr->StopEvent(eventId);
    }
}

class TimeIsTimeBeforeConfigLoad : public WorldScript {
public:

    TimeIsTimeBeforeConfigLoad() : WorldScript("TimeIsTimeBeforeConfigLoad") { }

    void OnBeforeConfigLoad(bool /*reload*/) override {
        stimeistime_enable = sConfigMgr->GetOption<bool>("TimeIsTime.Enable", true);
        stimeistime_announce = sConfigMgr->GetOption<bool>("TimeIsTime.Announce", true);
        stimeistime_speed_rate = sConfigMgr->GetOption<float>("TimeIsTime.SpeedRate", 1.0);
        stimeistime_hour_offset = sConfigMgr->GetOption<float>("TimeIsTime.HourOffset", 0.0);
        stimeistime_time_start = sConfigMgr->GetOption<int>("TimeIsTime.TimeStart", 0);
        stimeistime_realign_date = sConfigMgr->GetOption<bool>("TimeIsTime.RealignDate", false);
        stimeistime_realign_lookahead = sConfigMgr->GetOption<float>("TimeIsTime.RealignDateLookahead", 1.0);
        TimeIsTimeLoadIdList(sConfigMgr->GetOption<std::string>("TimeIsTime.StandardTimeMapIDs", ""),
                             "TimeIsTime.StandardTimeMapIDs", stimeistime_standard_time_maps);
        TimeIsTimeLoadIdList(sConfigMgr->GetOption<std::string>("TimeIsTime.AcceleratedGameEventIDs", ""),
                             "TimeIsTime.AcceleratedGameEventIDs", stimeistime_accelerated_events);
    }

    // Game events are loaded during world startup, well after the first config load, so the
    // takeover has to wait until here for its first pass. This hook runs from main() on the thread
    // that goes on to drive World::Update, which is the one every game event change has to be made
    // from -- see TimeIsTimeOnWorldThread.
    void OnStartup() override {
        stimeistime_world_thread = std::this_thread::get_id();
        TimeIsTimeAcquireGameEvents();
    }

    // The event table only exists once the world is up, so a first-load pass would find nothing;
    // on a reload it has to run again to pick up a changed rate or event list. The forced update
    // is for the other direction -- an event dropped from the list is handed back mid-cycle and
    // needs the core to re-evaluate it rather than wait out its next check.
    void OnAfterConfigLoad(bool reload) override {
        if (!reload)
            return;

        TimeIsTimeAcquireGameEvents();
        sWorld->ForceGameEventUpdate();
    }

    void OnUpdate(uint32 diff) override {
        TimeIsTimeUpdateGameEvents(diff);
    }
};

class TimeIsTime : public PlayerScript {
public:

    TimeIsTime() : PlayerScript("TimeIsTime", {
        PLAYERHOOK_ON_LOGIN,
        PLAYERHOOK_ON_SEND_INITIAL_PACKETS_BEFORE_ADD_TO_MAP,
        PLAYERHOOK_ON_MAP_CHANGED,
        PLAYERHOOK_ON_UPDATE
    }) { }

    void OnPlayerLogin(Player* player) override {
        if (stimeistime_enable && stimeistime_announce)
            ChatHandler(player->GetSession()).SendSysMessage("This server is running the |cff4CFF00TimeIsTime |rmodule");
    }

    void OnPlayerSendInitialPacketsBeforeAddToMap(Player* player, WorldPacket& data) override {
        if (!stimeistime_enable)
            return;

        time_t real_now = GameTime::GetGameTime().count();

        // On a standard-time map the packet the core just sent (real clock, normal speed) is
        // already correct, so leave it alone and only record which mode the client now holds.
        if (TimeIsTimeIsStandardTimeMap(player->GetMapId()))
        {
            TimeIsTimeClock* clock = player->CustomData.GetDefault<TimeIsTimeClock>(TIMEISTIME_CLOCK_KEY);
            clock->baseClientTime = real_now;
            clock->baseRealTime   = real_now;
            clock->lastDayIndex   = TimeIsTimeLocalDayIndex(real_now);
            clock->checkTimer     = 0;
            clock->standardTime   = true;
            clock->initialized    = true;
            return;
        }

        time_t speed_time = TimeIsTimeBaseClientTime();

        // Without this the date handed out at login is whatever the accelerated clock has
        // drifted to, which is already ahead of the server by the time the first accelerated
        // midnight has passed.
        if (stimeistime_realign_date)
            speed_time = TimeIsTimeRealignToServerDate(speed_time, real_now);

        data.Initialize(SMSG_LOGIN_SETTIMESPEED, 4 + 4 + 4);
        data.AppendPackedTime(speed_time);
        data << float(0.01666667f) * stimeistime_speed_rate;
        data << uint32(0);

        player->GetSession()->SendPacket(&data);

        TimeIsTimeClock* clock = player->CustomData.GetDefault<TimeIsTimeClock>(TIMEISTIME_CLOCK_KEY);
        clock->baseClientTime = speed_time;
        clock->baseRealTime   = real_now;
        clock->lastDayIndex   = TimeIsTimeLocalDayIndex(speed_time);
        clock->checkTimer     = 0;
        clock->standardTime   = false;
        clock->initialized    = true;
    }

    // Fires on every cross-map move (including the login add-to-map, where the clock state
    // written above makes it a no-op). Flips the client clock between the accelerated and
    // standard mode whenever a map boundary crossing calls for it.
    void OnPlayerMapChanged(Player* player) override {
        if (!stimeistime_enable)
            return;

        TimeIsTimeApplyMapTime(player);
    }

    void OnPlayerUpdate(Player* player, uint32 p_time) override {
        if (!stimeistime_enable || !stimeistime_realign_date)
            return;

        TimeIsTimeClock* clock = player->CustomData.Get<TimeIsTimeClock>(TIMEISTIME_CLOCK_KEY);
        if (!clock || !clock->initialized || clock->standardTime)
            return;

        clock->checkTimer += p_time;
        if (clock->checkTimer < TIMEISTIME_CHECK_INTERVAL)
            return;

        clock->checkTimer = 0;

        time_t real_now   = GameTime::GetGameTime().count();
        time_t client_now = TimeIsTimeCurrentClientTime(clock, real_now);

        int32 day_index = TimeIsTimeLocalDayIndex(client_now);
        if (day_index == clock->lastDayIndex)
            return;

        // The accelerated clock just rolled over midnight. Pin the date back to the server's
        // real one, which leaves the calendar parked until real time catches up.
        time_t realigned = TimeIsTimeRealignToServerDate(client_now, real_now);

        clock->lastDayIndex = TimeIsTimeLocalDayIndex(realigned);

        // At a speed rate of 1.0 the turnover already lands on the correct date, so there is
        // nothing to correct and the client is left alone.
        if (realigned == client_now)
            return;

        TimeIsTimeSendTimeSpeed(player, realigned, stimeistime_speed_rate);

        clock->baseClientTime = realigned;
        clock->baseRealTime   = real_now;
    }
};

void AddTimeIsTimeScripts() {
    new TimeIsTimeBeforeConfigLoad();
    new TimeIsTime();
}
