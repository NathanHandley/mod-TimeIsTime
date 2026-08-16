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
#include "GameTime.h"
#include "Log.h"
#include "Opcodes.h"
#include "StringConvert.h"
#include "Timer.h"
#include "Tokenize.h"
#include "WorldPacket.h"
#include "WorldSession.h"

#include <ctime>
#include <unordered_set>

static bool   stimeistime_enable,
              stimeistime_announce,
              stimeistime_realign_date;
static float  stimeistime_speed_rate,
              stimeistime_hour_offset,
              stimeistime_realign_lookahead;
static uint32 stimeistime_time_start;

// Map ids that keep the standard 24 hour clock instead of the accelerated one.
static std::unordered_set<uint32> stimeistime_standard_time_maps;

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

// Fills the standard-time map set from the comma delimited config string. Each token is
// either a single map id ("530") or an inclusive hyphenated range ("1-400").
static void TimeIsTimeLoadStandardTimeMaps(std::string const& mapList)
{
    stimeistime_standard_time_maps.clear();

    for (std::string_view token : Acore::Tokenize(mapList, ',', false))
    {
        token = TimeIsTimeTrimToken(token);
        if (token.empty())
            continue;

        size_t hyphen = token.find('-');
        if (hyphen == std::string_view::npos)
        {
            Optional<uint32> mapId = Acore::StringTo<uint32>(token);
            if (mapId)
                stimeistime_standard_time_maps.insert(*mapId);
            else
                LOG_ERROR("module", "TimeIsTime: Ignoring invalid map id '{}' in TimeIsTime.StandardTimeMapIDs", std::string(token));
            continue;
        }

        Optional<uint32> rangeFirst = Acore::StringTo<uint32>(TimeIsTimeTrimToken(token.substr(0, hyphen)));
        Optional<uint32> rangeLast  = Acore::StringTo<uint32>(TimeIsTimeTrimToken(token.substr(hyphen + 1)));
        if (!rangeFirst || !rangeLast || *rangeFirst > *rangeLast)
        {
            LOG_ERROR("module", "TimeIsTime: Ignoring invalid map id range '{}' in TimeIsTime.StandardTimeMapIDs", std::string(token));
            continue;
        }

        // No legitimate map id list is anywhere near this large; a wider range is a typo and
        // expanding it would chew through startup time and memory for nothing.
        if (uint64(*rangeLast) - uint64(*rangeFirst) >= 100000)
        {
            LOG_ERROR("module", "TimeIsTime: Ignoring implausibly large map id range '{}' in TimeIsTime.StandardTimeMapIDs", std::string(token));
            continue;
        }

        // Bounded by equality rather than <= so a range ending at the uint32 maximum
        // cannot wrap and loop forever.
        for (uint32 mapId = *rangeFirst;; ++mapId)
        {
            stimeistime_standard_time_maps.insert(mapId);
            if (mapId == *rangeLast)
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
        TimeIsTimeLoadStandardTimeMaps(sConfigMgr->GetOption<std::string>("TimeIsTime.StandardTimeMapIDs", ""));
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
