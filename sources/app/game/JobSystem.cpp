#include "app/game/JobSystem.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <functional> // std::hash: a salvage's seed

#include "app/game/Cargo.h"    // J6, J7: a delivery's boxes, a salvage's
#include "app/game/Race.h"
#include "app/game/RaceText.h" // LapText
#include "core/logging/Log.h"
#include "core/vfs/Vfs.h"      // Widen: a job's title may be any UTF-8
#include "input/InputActions.h"
#include "input/InputManager.h"
#include "rendering/debug/DebugDraw.h"

namespace game
{
namespace
{
constexpr float kPlaceShare[4] = { 1.0f, 0.6f, 0.35f, 0.15f }; // §3.4: a race's place
constexpr float kLevelShare[3] = { 0.6f, 1.0f, 1.5f };         // the rivals' level: easy, medium, hard
constexpr double kSplitSeconds = 2.0;                           // a gate's split stays on screen (the wall's s, as a status)
constexpr double kAbandonSeconds = 3.0;                         // the second J within this

double SteadySeconds()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::wstring Wide(const std::string& text) { return vfs::Widen(text); }

bool InHours(float hours, float from, float to)
{
    return from <= to ? hours >= from && hours < to : hours >= from || hours < to; // to < from: over midnight
}

std::string Escaped(const std::string& text)
{
    std::string out;
    for (const char c : text)
    {
        if (c == '"' || c == '\\') { out += '\\'; }
        if (static_cast<unsigned char>(c) < 0x20) { continue; }
        out += c;
    }
    return out;
}
} // namespace

float MedalWorth(Medal medal)
{
    switch (medal)
    {
    case Medal::Gold: return 1.0f;
    case Medal::Silver: return 0.6f;
    case Medal::Bronze: return 0.35f;
    default: return 0.0f;
    }
}

float RivalsFactor(const Job& job)
{
    if (job.rivals.empty()) { return kLevelShare[1]; } // the fleet's three, at medium (JobSystem::RivalsOf)
    float sum = 0.0f;
    for (const JobRival& rival : job.rivals) { sum += kLevelShare[std::clamp(rival.level, 0, 2)]; }
    return sum / static_cast<float>(job.rivals.size());
}

Medal MedalFor(const Job& job, const std::string& boat, float time)
{
    const auto par = job.par.find(boat);
    if (par == job.par.end() || !(time > 0.0f)) { return Medal::None; }
    if (time <= par->second * job.medals[0]) { return Medal::Gold; }
    if (time <= par->second * job.medals[1]) { return Medal::Silver; }
    if (time <= par->second * job.medals[2]) { return Medal::Bronze; }
    return Medal::None;
}

JobPay PayFor(const Job& job, const RaceResult& result, const JobRecord& before)
{
    JobPay pay;
    char why[200];
    if (!result.finished)
    {
        pay.why = job.kind == JobKind::Chase ? "it got away: nothing" : "did not finish: nothing";
        return pay;
    }
    switch (job.kind)
    {
    case JobKind::Race:
    {
        const float place = result.place >= 1 && result.place <= 4 ? kPlaceShare[result.place - 1] : 0.0f;
        const float rivals = RivalsFactor(job);
        pay.success = true;
        pay.coins = std::llround(static_cast<double>(job.reward) * place * rivals);
        std::snprintf(why, sizeof(why), "P%d of %d: %d x %.2f for the place x %.2f for the rivals", result.place, result.of, job.reward, place, rivals);
        pay.why = why;
        break;
    }
    case JobKind::TimeTrial:
    {
        pay.medal = MedalFor(job, result.boat, result.time);
        pay.success = pay.medal != Medal::None;
        if (job.par.find(result.boat) == job.par.end())
        {
            pay.why = "no par for " + result.boat + ": no medal";
            break;
        }
        if (pay.medal > before.medal)
        {
            // The difference of the rounded worths: what the medals paid adds up to the best one's worth exactly.
            pay.coins = std::llround(static_cast<double>(job.reward) * MedalWorth(pay.medal)) - std::llround(static_cast<double>(job.reward) * MedalWorth(before.medal));
            std::snprintf(why, sizeof(why), "%s (had %s): %d x (%.2f - %.2f)", MedalName(pay.medal), MedalName(before.medal), job.reward, MedalWorth(pay.medal),
                          MedalWorth(before.medal));
        }
        else
        {
            std::snprintf(why, sizeof(why), "%s, %s held already: nothing new", MedalName(pay.medal), MedalName(before.medal));
        }
        pay.why = why;
        break;
    }
    case JobKind::Chase:
        pay.success = true;
        pay.coins = job.reward;
        std::snprintf(why, sizeof(why), "caught in %.1f s: %d", result.time, job.reward);
        pay.why = why;
        break;
    default: pay.why = "a kind this build does not pay"; break;
    }
    return pay;
}

JobPay PayForDelivery(const Job& job, int delivered, bool inTime)
{
    JobPay pay;
    char why[200];
    const int cargo = std::max(job.cargo, 1);
    delivered = std::clamp(delivered, 0, cargo);
    if (!inTime)
    {
        std::snprintf(why, sizeof(why), "out of time (%.0f s): nothing", job.timeLimit);
        pay.why = why;
        return pay;
    }
    const float share = static_cast<float>(delivered) / static_cast<float>(cargo);
    pay.success = delivered > 0;
    pay.coins = std::llround(static_cast<double>(job.reward) * share);
    std::snprintf(why, sizeof(why), "%d of %d box(es) handed over: %d x %.2f", delivered, cargo, job.reward, share);
    pay.why = why;
    return pay;
}

const char* JobSystem::StateName(State state)
{
    switch (state)
    {
    case State::Taken: return "taken";
    case State::Running: return "running";
    case State::Result: return "result";
    default: return "none";
    }
}

bool JobBoard::InReach(Scene& /*scene*/, const Math::float3& feet, RenderableObject*& target) const
{
    target = nullptr; // a board is a place
    if (!jobs_.InSession()) { return false; }
    for (const Math::float3& board : jobs_.Boards())
    {
        const float dx = board.x - feet.x;
        const float dz = board.z - feet.z;
        if (dx * dx + dz * dz <= kJobBoardReach * kJobBoardReach && std::fabs(board.y - feet.y) <= kJobBoardReach) { return true; }
    }
    return false;
}

bool JobBoard::Use(Scene& /*scene*/, RenderableObject* /*target*/) { return jobs_.OpenBoard(); }

void JobSystem::Begin(const LevelGameData& data)
{
    inSession_ = true;
    jobs_ = data.jobs;
    boards_ = data.boards;
    level_ = data.course.level;
    active_ = -1;
    ticket_ = 0;
    lastSerial_ = 0;
    boardOpen_ = boardFresh_ = resultOpen_ = resultFresh_ = false;
    outcome_ = Outcome{};
    splitsSeen_ = 0;
    splitUntil_ = 0.0;
    abandonAskedAt_ = -1.0e9;
    lampsOf_.assign(jobs_.size(), -1);
    lampOrders_.clear();
    bought_.clear();
    deliveryClock_ = 0.0f;
    routes_.assign(jobs_.size(), Route{});
    for (std::size_t i = 0; i < jobs_.size(); ++i)
    {
        // J6, J7: a cargo job's zones by their names -- a spline, a name two zones share or none is an Error naming the job.
        const Job& job = jobs_[i];
        if (!IsCargoJob(job.kind)) { continue; }
        Route& route = routes_[i];
        std::string why;
        const std::string& source = job.kind == JobKind::Salvage ? job.at : job.from;
        const GameZone* from = source.empty() ? nullptr : FindZone(data, source, why);
        if (source.empty()) { why = job.kind == JobKind::Salvage ? "has no 'at' zone" : "has no 'from' zone"; }
        const GameZone* to = !from ? nullptr : job.to.empty() ? nullptr : FindZone(data, job.to, why);
        if (from && job.to.empty()) { why = "has no 'to' zone"; }
        if (from && to)
        {
            route.ok = true;
            route.from = from->footprint;
            route.to = to->footprint;
            continue;
        }
        route.why = why;
        LOG_ERROR(logging::LogCategory::App, "job: '{}' ({}) cannot be taken -- {}", job.name, JobKindName(job.kind), why);
    }
    for (Job& job : jobs_)
    {
        job.key = JobKeyOf(level_, job);
        if (job.id == 0)
        {
            LOG_WARNING(logging::LogCategory::App, "job: '{}' has no id in the level: its progress is kept under its name ({}) and is lost if it is renamed", job.name,
                        job.key);
        }
        for (const std::string& problem : job.problems) { LOG_WARNING(logging::LogCategory::App, "job: '{}' {}", job.name, problem); }
        for (const std::string& name : job.required)
        {
            if (!FindByName(name)) { LOG_WARNING(logging::LogCategory::App, "job: '{}' requires '{}', which this level does not have: it cannot be taken", job.name, name); }
        }
    }
    for (std::size_t i = 0; i < jobs_.size(); ++i)
    {
        for (std::size_t j = i + 1; j < jobs_.size(); ++j)
        {
            if (jobs_[i].key == jobs_[j].key)
            {
                LOG_WARNING(logging::LogCategory::App, "job: '{}' and '{}' share the profile's key {}: they share their progress", jobs_[i].name, jobs_[j].name, jobs_[i].key);
            }
        }
    }
    if (!jobs_.empty() || !boards_.empty())
    {
        LOG_INFO(logging::LogCategory::App, "jobs: {} on the board, {} board(s) in the level", jobs_.size(), boards_.size());
    }
}

void JobSystem::End()
{
    if (const Job* job = Active()) { LOG_INFO(logging::LogCategory::App, "job: '{}' ends with the session, not done", job->Title()); }
    if (Active() && IsCargoJob(Active()->kind)) { cargo_.Disarm(); }
    inSession_ = false;
    active_ = -1;
    ticket_ = 0;
    deliveryClock_ = 0.0f;
    boardOpen_ = resultOpen_ = false;
    splitUntil_ = 0.0;
    lampOrders_.clear(); // the scene's labels are released whole (OnSessionEnd)
}

void JobSystem::OnLevelGone()
{
    // Its race's grid went with the race's level (Race::Forget), a delivery's boxes with its objects (CargoSystem's own
    // OnLevelGone); the next level's data comes with OnSessionBegin.
    active_ = -1;
    ticket_ = 0;
    lastSerial_ = 0;
    deliveryClock_ = 0.0f;
    boardOpen_ = resultOpen_ = false;
}

JobSystem::State JobSystem::GetState() const
{
    if (resultOpen_) { return State::Result; }
    if (active_ < 0) { return State::None; }
    if (IsCargoJob(Active()->kind)) { return cargo_.Status().phase == CargoStatus::Phase::Waiting ? State::Taken : State::Running; }
    return ticket_ != 0 && race_.RaceJob() == ticket_ ? State::Running : State::Taken;
}

const Job* JobSystem::FindByName(const std::string& name) const
{
    for (const Job& job : jobs_)
    {
        if (job.name == name) { return &job; }
    }
    return nullptr;
}

JobRecord JobSystem::RecordOf(const Job& job) const
{
    if (!profile_.IsOpen()) { return {}; }
    const auto it = profile_.Data().jobs.find(job.key);
    return it != profile_.Data().jobs.end() ? it->second : JobRecord{};
}

bool JobSystem::Done(const Job& job) const { return RecordOf(job).done || (job.kind == JobKind::Purchase && Bought(job)); }

bool JobSystem::Bought(const Job& job) const
{
    if (!profile_.IsOpen() || job.unlock.empty()) { return false; }
    return profile_.Data().unlocked.count(UnlockKeyOf(level_, job.unlock)) != 0;
}

std::vector<std::string> JobSystem::BoughtLabels() const
{
    std::vector<std::string> labels;
    if (!profile_.IsOpen()) { return labels; }
    const std::string prefix = UnlockKeyOf(level_, std::string());
    for (const std::string& key : profile_.Data().unlocked)
    {
        if (key.size() > prefix.size() && key.compare(0, prefix.size(), prefix) == 0) { labels.push_back(key.substr(prefix.size())); }
    }
    return labels;
}

std::vector<JobSystem::LampOrder> JobSystem::TakeLampOrders()
{
    std::vector<LampOrder> orders;
    orders.swap(lampOrders_);
    return orders;
}

std::string JobSystem::FleetBoat(const std::string& kind, std::size_t next, std::string* why) const
{
    const std::vector<std::string>& fleet = race_.Fleet();
    if (fleet.empty())
    {
        if (why) { *why = "no boat races on this level (none carries raceBot)"; }
        return {};
    }
    if (kind.empty()) { return fleet[next % fleet.size()]; }
    for (const std::string& one : fleet)
    {
        if (BoatKindOf(one) == kind) { return one; }
    }
    if (why) { *why = "no boat of kind '" + kind + "' races here (with raceBot)"; }
    return {};
}

bool JobSystem::RivalsOf(const Job& job, std::vector<RaceGridBoat>& out, std::string* why) const
{
    out.clear();
    std::vector<JobRival> rivals = job.rivals;
    if (rivals.empty()) { rivals.assign(kMaxJobRivals, JobRival{}); } // the fleet's kinds in turn, at medium
    for (std::size_t i = 0; i < rivals.size(); ++i)
    {
        const std::string asset = FleetBoat(rivals[i].kind, i, why);
        if (asset.empty()) { return false; }
        out.push_back(RaceGridBoat{ asset, std::clamp(rivals[i].level, 0, 2) });
    }
    return true;
}

bool JobSystem::Available(std::size_t index, std::string* why) const
{
    const auto refuse = [&](std::string text) {
        if (why) { *why = std::move(text); }
        return false;
    };
    if (index >= jobs_.size()) { return refuse("no such job"); }
    if (!inSession_) { return refuse("no play session"); }
    if (!profile_.IsOpen()) { return refuse("no profile is open"); }
    const Job& job = jobs_[index];
    if (job.kind == JobKind::Unknown) { return refuse("its kind '" + job.kindName + "' is not in this version"); }
    for (const std::string& name : job.required)
    {
        const Job* other = FindByName(name);
        if (!other) { return refuse("needs '" + name + "', which this level does not have"); }
        if (!Done(*other)) { return refuse("needs '" + other->Title() + "' done first"); }
    }
    if (job.hoursFrom >= 0.0f && hours_ >= 0.0f && !InHours(hours_, job.hoursFrom, job.hoursTo))
    {
        return refuse("from " + ClockText(job.hoursFrom) + " to " + ClockText(job.hoursTo));
    }
    if (job.kind == JobKind::Purchase)
    {
        if (job.unlock.empty()) { return refuse("sells no lamp (no 'unlock')"); }
        if (Bought(job)) { return refuse("bought"); }
        if (LampsOf(index) == 0) { return refuse("no lamp of the level carries '" + job.unlock + "'"); }
        const std::int64_t coins = profile_.Data().coins;
        if (coins < job.price) { return refuse("costs " + std::to_string(job.price) + ", " + std::to_string(coins) + " in hand"); }
        return true;
    }
    if (IsCargoJob(job.kind))
    {
        const Route* route = RouteOf(index);
        if (!route || !route->ok) { return refuse(route ? route->why : std::string("its zones were not read")); }
        return true;
    }
    if (!race_.HasCourse(job.track)) { return refuse("the level has no course '" + TrackDisplayName(job.track) + "'"); }
    if (job.kind == JobKind::Race)
    {
        std::vector<RaceGridBoat> boats;
        std::string because;
        if (!RivalsOf(job, boats, &because)) { return refuse(because); }
    }
    if (job.kind == JobKind::Chase)
    {
        std::string because;
        if (FleetBoat(job.boat, 0, &because).empty()) { return refuse(because); }
    }
    return true;
}

bool JobSystem::OpenBoard()
{
    if (!inSession_) { return false; }
    if (!boardOpen_) { boardFresh_ = true; }
    boardOpen_ = true;
    resultOpen_ = false; // one window at a time
    LOG_INFO(logging::LogCategory::App, "job: the board is open ({} job(s), {} coin(s))", jobs_.size(), profile_.IsOpen() ? profile_.Data().coins : 0);
    return true;
}

void JobSystem::CloseWindows()
{
    boardOpen_ = false;
    resultOpen_ = false;
}

bool JobSystem::Accept(int n, std::string* why)
{
    std::string because;
    const auto refuse = [&](std::string text) {
        LOG_WARNING(logging::LogCategory::App, "job: #{} not taken -- {}", n, text);
        if (why) { *why = std::move(text); }
        return false;
    };
    if (!inSession_) { return refuse("no play session"); }
    if (n < 1 || n > static_cast<int>(jobs_.size())) { return refuse("the board has " + std::to_string(jobs_.size()) + " job(s)"); }
    const std::size_t index = static_cast<std::size_t>(n - 1);
    if (jobs_[index].kind == JobKind::Purchase) // bought at once: nothing is taken, the job in hand (if any) goes on
    {
        if (!Available(index, &because)) { return refuse("'" + jobs_[index].Title() + "' " + because); }
        return Buy(index, why);
    }
    if (const Job* taken = Active()) { return refuse("'" + taken->Title() + "' is taken: abandon it first (one job at a time)"); }
    if (!Available(index, &because)) { return refuse("'" + jobs_[index].Title() + "' " + because); }
    const Job& job = jobs_[index];
    if (IsCargoJob(job.kind))
    {
        // Its boxes wait for a boat at its helm, in `from` or afloat in `at`; no race, no grid. A salvage's lie where the job's
        // own key puts them: the same places each time.
        const Route& route = routes_[index];
        const bool salvage = job.kind == JobKind::Salvage;
        active_ = static_cast<int>(index);
        ticket_ = 0;
        deliveryClock_ = 0.0f;
        if (salvage) { cargo_.ArmSalvage(route.from, route.to, job.cargo, std::hash<std::string>{}(job.key)); }
        else { cargo_.Arm(route.from, route.to, job.cargo); }
        boardOpen_ = false;
        resultOpen_ = false;
        abandonAskedAt_ = -1.0e9;
        LOG_INFO(logging::LogCategory::App, "job: taken '{}' ({}, {} box(es) '{}' -> '{}', {} coin(s), {:.0f} s, key {})", job.Title(), JobKindName(job.kind), job.cargo,
                 salvage ? job.at : job.from, job.to, job.reward, job.timeLimit, job.key);
        return true;
    }
    RaceGrid grid;
    grid.track = job.track;
    grid.laps = job.laps;
    grid.watch = -1;
    if (job.kind == JobKind::Race && !RivalsOf(job, grid.boats, &because)) { return refuse(because); } // a time trial's: nobody
    if (job.kind == JobKind::Chase)
    {
        const std::string runaway = FleetBoat(job.boat, 0, &because);
        if (runaway.empty()) { return refuse(because); }
        grid.chase = true;
        grid.boats.push_back(RaceGridBoat{ runaway, 2, job.pace }); // a hard bot's line, held back by its pace alone
    }
    active_ = static_cast<int>(index);
    ticket_ = ++nextTicket_;
    grid.job = ticket_;
    race_.SetNextGrid(grid);
    boardOpen_ = false;
    resultOpen_ = false;
    splitsSeen_ = 0;
    abandonAskedAt_ = -1.0e9;
    LOG_INFO(logging::LogCategory::App, "job: taken '{}' ({}, {} coin(s), key {}), ticket #{}", job.Title(), JobKindName(job.kind), job.reward, job.key, ticket_);
    return true;
}

bool JobSystem::Buy(std::size_t index, std::string* why)
{
    const Job& job = jobs_[index];
    if (!profile_.IsOpen())
    {
        if (why) { *why = "no profile is open"; }
        return false;
    }
    ProfileData& data = profile_.Edit();
    data.coins = std::max<std::int64_t>(data.coins - job.price, 0);
    data.unlocked.insert(UnlockKeyOf(level_, job.unlock));
    data.jobs[job.key].done = true; // what a `requires` naming it reads
    const bool saved = profile_.Save();
    lampOrders_.push_back(LampOrder{ job.unlock, true, false }); // they warm up as at dusk
    bought_ = job.Title();
    LOG_INFO(logging::LogCategory::App, "job: bought '{}' -- lamps '{}' ({} in the level) come on; -{} coin(s), {} now{}", job.Title(), job.unlock, LampsOf(index),
             job.price, data.coins, saved ? "" : " (the profile was NOT written)");
    return true;
}

bool JobSystem::Abandon(const char* how)
{
    const Job* job = Active();
    if (!job)
    {
        LOG_INFO(logging::LogCategory::App, "job: nothing to abandon ({})", how);
        return false;
    }
    const bool boxes = IsCargoJob(job->kind);
    LOG_INFO(logging::LogCategory::App, "job: '{}' abandoned ({}){}", job->Title(), how,
             boxes ? ": its boxes go" : GetState() == State::Running ? ": its race goes on and pays nothing" : "");
    if (boxes) { cargo_.Disarm(); }
    else { race_.ClearNextGrid(); }
    active_ = -1;
    ticket_ = 0;
    deliveryClock_ = 0.0f;
    splitUntil_ = 0.0;
    return true;
}

void JobSystem::OnKeys(InputManager& input)
{
    if (!inSession_ || !input.TakeActionPress(actions::kAbandonJob) || !Active()) { return; }
    const double now = SteadySeconds();
    if (now - abandonAskedAt_ <= kAbandonSeconds)
    {
        abandonAskedAt_ = -1.0e9;
        Abandon("the J key");
    }
    else { abandonAskedAt_ = now; }
}

void JobSystem::Tick(float hours, float deltaTime) // a split's time on screen is the wall's (SteadySeconds)
{
    if (!inSession_) { return; }
    hours_ = hours;
    // A cargo job: its clock runs while the boxes are aboard, a salvage's from the boat's coming for them (the world's s);
    // handed over, or past its time, it is paid.
    if (const Job* delivery = Active(); delivery && IsCargoJob(delivery->kind))
    {
        const CargoStatus& cargo = cargo_.Status();
        if (cargo.phase == CargoStatus::Phase::Loaded || cargo.phase == CargoStatus::Phase::Delivered) { deliveryClock_ += deltaTime; }
        if (cargo.phase == CargoStatus::Phase::Delivered) { SettleDelivery(cargo.delivered, delivery->timeLimit <= 0.0f || deliveryClock_ <= delivery->timeLimit); }
        else if (cargo.phase == CargoStatus::Phase::Loaded && delivery->timeLimit > 0.0f && deliveryClock_ > delivery->timeLimit) { SettleDelivery(0, false); }
    }
    // A time trial's gates: the race's clock at each, against the best run's at the same one.
    const Job* job = Active();
    if (job && job->kind == JobKind::TimeTrial && GetState() == State::Running)
    {
        const std::vector<float>& splits = race_.PlayerSplits();
        const std::vector<RaceGate>& gates = race_.Track().Gates();
        if (splits.size() < splitsSeen_) { splitsSeen_ = 0; } // a new start
        const JobRecord best = RecordOf(*job);
        while (splitsSeen_ < splits.size())
        {
            const std::size_t index = splitsSeen_++;
            if (index == 0 || gates.empty()) { continue; } // the start line: "GO!" says it
            const int gate = gates[index % gates.size()].number;
            wchar_t text[64];
            if (index < best.splits.size()) { std::swprintf(text, sizeof(text) / sizeof(text[0]), L"GATE %d  %+.1f s", gate, splits[index] - best.splits[index]); }
            else { std::swprintf(text, sizeof(text) / sizeof(text[0]), L"GATE %d  %ls", gate, Wide(LapText(splits[index])).c_str()); }
            splitText_ = text;
            splitUntil_ = SteadySeconds() + kSplitSeconds;
        }
    }
    else { splitsSeen_ = 0; }
    Settle(race_.PlayerResult());
}

void JobSystem::Settle(const RaceResult& result)
{
    if (result.serial == 0 || result.serial == lastSerial_) { return; }
    lastSerial_ = result.serial;
    const Job* active = Active();
    if (!result.player || !active || result.job == 0 || result.job != ticket_) { return; } // a race without this job pays nothing
    const Job& job = *active;
    const JobRecord before = RecordOf(job);
    const JobPay pay = PayFor(job, result, before);
    std::int64_t coins = 0;
    if (profile_.IsOpen())
    {
        if (pay.success || pay.coins != 0 || result.finished)
        {
            ProfileData& data = profile_.Edit();
            JobRecord& record = data.jobs[job.key];
            if (pay.success) { record.done = true; }
            if (result.finished && result.time > 0.0f && (record.best <= 0.0f || result.time < record.best))
            {
                record.best = result.time;
                record.splits = result.splits;
            }
            if (pay.medal > record.medal) { record.medal = pay.medal; }
            data.coins = std::max<std::int64_t>(data.coins + pay.coins, 0);
            profile_.Save();
        }
        coins = profile_.Data().coins;
    }
    outcome_ = Outcome{};
    outcome_.valid = true;
    outcome_.name = job.name;
    outcome_.title = job.Title();
    outcome_.kind = job.kind;
    outcome_.finished = result.finished;
    outcome_.place = result.place;
    outcome_.of = result.of;
    outcome_.time = result.time;
    outcome_.penalty = result.penalty;
    outcome_.missed = result.missed;
    outcome_.boat = result.boat;
    outcome_.pay = pay;
    outcome_.medalBefore = before.medal;
    outcome_.bestBefore = before.best;
    outcome_.coins = coins;
    LOG_INFO(logging::LogCategory::App, "job: '{}' -- {}; paid {} coin(s), {} now{}", job.Title(), pay.why, pay.coins, coins, pay.success ? ", done" : "");
    // The job is over: its grid goes, the board is the way to the next.
    race_.ClearNextGrid();
    active_ = -1;
    ticket_ = 0;
    boardOpen_ = false;
    resultOpen_ = true;
    resultFresh_ = true;
}

void JobSystem::SettleDelivery(int delivered, bool inTime)
{
    const Job* active = Active();
    if (!active || !IsCargoJob(active->kind)) { return; }
    const Job& job = *active;
    const CargoStatus cargo = cargo_.Status();
    const JobPay pay = PayForDelivery(job, delivered, inTime);
    std::int64_t coins = 0;
    if (profile_.IsOpen())
    {
        ProfileData& data = profile_.Edit();
        if (pay.success) { data.jobs[job.key].done = true; }
        data.coins = std::max<std::int64_t>(data.coins + pay.coins, 0);
        profile_.Save();
        coins = profile_.Data().coins;
    }
    outcome_ = Outcome{};
    outcome_.valid = true;
    outcome_.name = job.name;
    outcome_.title = job.Title();
    outcome_.kind = job.kind;
    outcome_.finished = inTime && delivered > 0;
    outcome_.time = deliveryClock_;
    outcome_.delivered = delivered;
    outcome_.cargo = job.cargo;
    outcome_.shed = cargo.shed;
    outcome_.inTime = inTime;
    outcome_.boat = cargo.boat;
    outcome_.pay = pay;
    outcome_.coins = coins;
    LOG_INFO(logging::LogCategory::App, "job: '{}' -- {}; {:.1f} s, {} box(es) shed on the way; paid {} coin(s), {} now{}", job.Title(), pay.why, deliveryClock_, cargo.shed,
             pay.coins, coins, pay.success ? ", done" : "");
    cargo_.Disarm(); // its boxes go at the next hand-over, together
    active_ = -1;
    ticket_ = 0;
    deliveryClock_ = 0.0f;
    boardOpen_ = false;
    resultOpen_ = true;
    resultFresh_ = true;
}

std::wstring JobSystem::HudLine() const
{
    const Job* job = Active();
    if (!inSession_ || !job) { return {}; }
    wchar_t line[400];
    std::wstring text;
    if (job->kind == JobKind::TimeTrial)
    {
        const JobRecord record = RecordOf(*job);
        const std::string boat = race_.HelmBoat();
        const auto par = job->par.find(boat);
        std::wstring medals;
        if (par != job->par.end())
        {
            medals = L"gold " + Wide(LapText(par->second * job->medals[0])) + L"  silver " + Wide(LapText(par->second * job->medals[1])) + L"  bronze " +
                     Wide(LapText(par->second * job->medals[2]));
        }
        else if (!boat.empty()) { medals = L"no par for " + Wide(boat) + L": no medal on it"; }
        std::swprintf(line, sizeof(line) / sizeof(line[0]), L"JOB '%ls' (time trial, %d coins)   %ls   best %ls   held %hs", Wide(job->Title()).c_str(), job->reward,
                      medals.c_str(), Wide(LapText(record.best)).c_str(), MedalName(record.medal));
    }
    else if (IsCargoJob(job->kind))
    {
        // §3.5: "CARGO 3/4 | 2:41" -- aboard of the job's, the time left (or run, with no limit); the HUD font has no middle
        // dot (text/FontGenerator.cpp: ASCII and Cyrillic).
        const CargoStatus& cargo = cargo_.Status();
        const bool salvage = job->kind == JobKind::Salvage;
        const float shown = job->timeLimit > 0.0f ? std::max(job->timeLimit - deliveryClock_, 0.0f) : deliveryClock_;
        const int seconds = static_cast<int>(std::ceil(shown));
        if (cargo.phase == CargoStatus::Phase::Waiting)
        {
            const std::wstring note = cargo.note.empty() ? std::wstring() : L"   " + Wide(cargo.note);
            if (salvage)
            {
                std::swprintf(line, sizeof(line) / sizeof(line[0]), L"JOB '%ls' (salvage, %d coins)   %d box(es) afloat in '%ls': a boat's helm there%ls",
                              Wide(job->Title()).c_str(), job->reward, cargo.afloat, Wide(job->at).c_str(), note.c_str());
            }
            else
            {
                std::swprintf(line, sizeof(line) / sizeof(line[0]), L"JOB '%ls' (delivery, %d coins)   %d box(es) wait in '%ls': a boat's helm in it, slow%ls",
                              Wide(job->Title()).c_str(), job->reward, job->cargo, Wide(job->from).c_str(), note.c_str());
            }
        }
        else
        {
            // The boxes in the water: how many, and how one is taken up; with every slot full, what is left is.
            std::wstring afloat;
            if (cargo.afloat > 0)
            {
                afloat = L"   " + std::to_wstring(cargo.afloat) + (cargo.held < cargo.slots ? L" afloat: lie still by one to take it up" : L" afloat, the deck is full");
            }
            std::swprintf(line, sizeof(line) / sizeof(line[0]), L"CARGO %d/%d | %d:%02d%ls   to '%ls'%ls%ls", cargo.held, job->cargo, seconds / 60, seconds % 60,
                          job->timeLimit > 0.0f ? L"" : L" run", Wide(job->to).c_str(), afloat.c_str(),
                          cargo.note.empty() ? L"" : (L"   " + Wide(cargo.note)).c_str());
        }
    }
    else
    {
        if (job->kind == JobKind::Chase) { std::swprintf(line, sizeof(line) / sizeof(line[0]), L"JOB '%ls' (chase, %d coins)", Wide(job->Title()).c_str(), job->reward); }
        else std::swprintf(line, sizeof(line) / sizeof(line[0]), L"JOB '%ls' (race, %d coins at P1)", Wide(job->Title()).c_str(),
                      static_cast<int>(std::lround(static_cast<float>(job->reward) * RivalsFactor(*job))));
    }
    text = line;
    if (GetState() == State::Taken && !IsCargoJob(job->kind)) { text += L"   at a helm: its course's zone"; }
    text += SteadySeconds() - abandonAskedAt_ <= kAbandonSeconds ? L"   J AGAIN: ABANDON IT" : L"   J J abandon";
    return text;
}

std::wstring JobSystem::BigText() const
{
    return inSession_ && SteadySeconds() < splitUntil_ ? splitText_ : std::wstring();
}

void JobSystem::OnDebugDraw(DebugDrawSystem& draw) const
{
    if (!inSession_) { return; }
    // A beacon over each job (§3.3: where it is seen), the taken one's alone while it is taken; a post at each board.
    const Job* taken = Active();
    for (const Job& job : jobs_)
    {
        if ((taken && taken != &job) || job.kind == JobKind::Purchase) { continue; } // a purchase is the board's: no beacon
        const float strength = taken ? 0.45f : 0.25f;
        const Math::float4 colour = job.kind == JobKind::TimeTrial ? Math::float4(1.0f, 0.8f, 0.2f, strength)
                                  : job.kind == JobKind::Chase     ? Math::float4(1.0f, 0.35f, 0.25f, strength)
                                                                   : Math::float4(0.25f, 0.8f, 1.0f, strength);
        draw.AddBox(Math::float3(job.position.x, job.position.y + 12.0f, job.position.z), Math::float3(0.5f, 12.0f, 0.5f), Math::quat(), colour, false);
    }
    for (const Math::float3& board : boards_)
    {
        draw.AddBox(Math::float3(board.x, board.y + 3.0f, board.z), Math::float3(0.12f, 0.6f, 0.12f), Math::quat(), Math::float4(1.0f, 1.0f, 1.0f, 0.5f), false);
    }
    // A taken cargo job: the zone of its phase -- `from` (a salvage's `at`) while its boxes wait, `to` while they ride --
    // outlined on the water, a post at its middle.
    if (taken && IsCargoJob(taken->kind) && active_ >= 0 && static_cast<std::size_t>(active_) < routes_.size() && routes_[static_cast<std::size_t>(active_)].ok)
    {
        const Route& route = routes_[static_cast<std::size_t>(active_)];
        const bool waiting = cargo_.Status().phase == CargoStatus::Phase::Waiting;
        const levelzone::Footprint& zone = waiting ? route.from : route.to;
        const Math::float4 colour = waiting ? Math::float4(0.3f, 1.0f, 0.4f, 0.9f) : Math::float4(1.0f, 0.55f, 0.15f, 0.9f);
        const auto at = [&](float x, float z) { return levelzone::PointOf(zone, x, z) + Math::float3(0.0f, 0.3f, 0.0f); };
        if (zone.shape == levelzone::Shape::Rect)
        {
            const float hx = zone.halfX;
            const float hz = zone.halfZ;
            draw.AddLine(at(-hx, -hz), at(hx, -hz), colour);
            draw.AddLine(at(hx, -hz), at(hx, hz), colour);
            draw.AddLine(at(hx, hz), at(-hx, hz), colour);
            draw.AddLine(at(-hx, hz), at(-hx, -hz), colour);
        }
        else
        {
            constexpr int kSides = 48;
            for (int i = 0; i < kSides; ++i)
            {
                const float t0 = 6.2831853f * static_cast<float>(i) / kSides;
                const float t1 = 6.2831853f * static_cast<float>(i + 1) / kSides;
                draw.AddLine(at(zone.halfX * std::cos(t0), zone.halfZ * std::sin(t0)), at(zone.halfX * std::cos(t1), zone.halfZ * std::sin(t1)), colour);
            }
        }
        draw.AddBox(Math::float3(zone.centre.x, zone.centre.y + 8.0f, zone.centre.z), Math::float3(0.3f, 8.0f, 0.3f), Math::quat(),
                    Math::float4(colour.x, colour.y, colour.z, 0.35f), false);
    }
}

std::string JobSystem::ReadoutJson() const
{
    const Job* job = Active();
    std::string out = ",\"job\":{\"session\":" + std::string(inSession_ ? "true" : "false") + ",\"state\":\"" + StateName(GetState()) + "\"";
    out += ",\"board\":" + std::string(boardOpen_ ? "true" : "false") + ",\"resultOpen\":" + std::string(resultOpen_ ? "true" : "false");
    out += ",\"ticket\":" + std::to_string(ticket_);
    out += ",\"name\":\"" + Escaped(job ? job->name : std::string()) + "\",\"key\":\"" + Escaped(job ? job->key : std::string()) + "\",\"kind\":\"" +
           (job ? JobKindName(job->kind) : "") + "\"";
    char item[1600];
    std::snprintf(item, sizeof(item), ",\"timeLimit\":%.1f,\"hours\":%.3f,\"split\":\"%s\",\"deliveryClock\":%.2f", job ? job->timeLimit : 0.0f, hours_,
                  SteadySeconds() < splitUntil_ ? "shown" : "", deliveryClock_);
    out += item;
    out += cargo_.StatusJson(); // J6: the boxes, whether a delivery is taken or not (objects: 0 after Stop)
    out += ",\"jobs\":[";
    for (std::size_t i = 0; i < jobs_.size(); ++i)
    {
        const Job& one = jobs_[i];
        std::string why;
        const bool available = Available(i, &why);
        const JobRecord record = RecordOf(one);
        std::snprintf(item, sizeof(item), "%s{\"n\":%zu,\"name\":\"%s\",\"key\":\"%s\",\"kind\":\"%s\",\"reward\":%d,\"available\":%s,\"why\":\"%s\",\"done\":%s,\"best\":%.3f,"
                                          "\"medal\":\"%s\",\"splits\":%zu,\"problems\":%zu",
                      i > 0 ? "," : "", i + 1, Escaped(one.name).c_str(), Escaped(one.key).c_str(), JobKindName(one.kind), one.reward, available ? "true" : "false",
                      Escaped(why).c_str(), record.done ? "true" : "false", record.best, MedalName(record.medal), record.splits.size(), one.problems.size());
        out += item;
        if (one.kind == JobKind::Purchase)
        {
            std::snprintf(item, sizeof(item), ",\"unlock\":\"%s\",\"price\":%d,\"lamps\":%d,\"bought\":%s", Escaped(one.unlock).c_str(), one.price, LampsOf(i),
                          Bought(one) ? "true" : "false");
            out += item;
        }
        if (IsCargoJob(one.kind))
        {
            const Route* route = RouteOf(i);
            const bool salvage = one.kind == JobKind::Salvage;
            std::snprintf(item, sizeof(item), ",\"%s\":\"%s\",\"to\":\"%s\",\"cargo\":%d,\"route\":%s", salvage ? "at" : "from",
                          Escaped(salvage ? one.at : one.from).c_str(), Escaped(one.to).c_str(), one.cargo, route && route->ok ? "true" : "false");
            out += item;
        }
        out += "}";
    }
    out += "]";
    out += ",\"lampsHeld\":" + std::string(lampsHeld_ ? "true" : "false") + ",\"boughtLabels\":[";
    const std::vector<std::string> labels = BoughtLabels();
    for (std::size_t i = 0; i < labels.size(); ++i) { out += (i > 0 ? ",\"" : "\"") + Escaped(labels[i]) + "\""; }
    out += "]";
    if (outcome_.valid)
    {
        std::snprintf(item, sizeof(item),
                      ",\"result\":{\"name\":\"%s\",\"kind\":\"%s\",\"finished\":%s,\"place\":%d,\"of\":%d,\"time\":%.3f,\"penalty\":%.3f,\"missed\":%d,\"boat\":\"%s\","
                      "\"success\":%s,\"medal\":\"%s\",\"medalBefore\":\"%s\",\"paid\":%lld,\"coins\":%lld,\"why\":\"%s\"}",
                      Escaped(outcome_.name).c_str(), JobKindName(outcome_.kind), outcome_.finished ? "true" : "false", outcome_.place, outcome_.of, outcome_.time,
                      outcome_.penalty, outcome_.missed, Escaped(outcome_.boat).c_str(), outcome_.pay.success ? "true" : "false", MedalName(outcome_.pay.medal),
                      MedalName(outcome_.medalBefore), static_cast<long long>(outcome_.pay.coins), static_cast<long long>(outcome_.coins), Escaped(outcome_.pay.why).c_str());
        out += item;
        if (IsCargoJob(outcome_.kind))
        {
            out.pop_back(); // the result's closing brace: its boxes' numbers go in it
            std::snprintf(item, sizeof(item), ",\"delivered\":%d,\"cargo\":%d,\"shed\":%d,\"inTime\":%s}", outcome_.delivered, outcome_.cargo, outcome_.shed,
                          outcome_.inTime ? "true" : "false");
            out += item;
        }
    }
    out += "}";
    return out;
}
} // namespace game
