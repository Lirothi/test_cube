#pragma once
// The player's progress (docs/gameplay_activities_plan.md §3.2, step J1): the coins, by job -- done, the best time, the
// medal, the best run's splits -- the lights bought and the finds collected. A JSON file the game writes whole (temp +
// rename) through vfs::Writable::Saved: data/save/player.json is slot 0, the player's; data/save/tmp_<n>.json are slots
// 1-9, the scripts' and the gates' (a check never touches slot 0). In a packaged build the files live in the user's
// folder (<user>/save, read back through the user overlay "data/save/").
//
// The slot is the SESSION's: profile.slot is read when a session begins, the profile remembers the path it was read from
// and writes only there. A write of profile.slot in the middle of a session -- reset_settings makes one, putting back the
// value before its series -- waits for the next session (a Warning says so): a check that played on after a reset would
// otherwise have earned into the player's own file. Outside a session there is no profile in memory.
//
// Where a field has another type than the one read (a person edited the file), it reads as its default with a Warning
// naming the file; a file that does not parse, or is not an object, is set aside (<name>.unreadable.json) and the
// profile starts empty. Nothing in it throws out of a frame.
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace game
{
// A time trial's medal (§3.4): the higher the better; the file says "bronze", "silver", "gold".
enum class Medal : std::uint8_t
{
    None,
    Bronze,
    Silver,
    Gold,
};
const char* MedalName(Medal medal); // "none", "bronze", "silver", "gold"

// What the profile keeps of a job (its key: the level's file name and the job object's id, §3.2 -- step J2 makes it).
struct JobRecord
{
    bool done = false;          // succeeded once (what `requires` and the board read)
    float best = 0.0f;          // the best time, s (0 = none); kept to the millisecond
    Medal medal = Medal::None;
    std::vector<float> splits;  // the best run's time at each gate, s

    bool operator==(const JobRecord&) const = default;
};

// What the file holds.
struct ProfileData
{
    std::int64_t coins = 0;
    std::map<std::string, JobRecord> jobs;
    std::set<std::string> unlocked;   // the light labels bought (`unlock`, §3.6)
    std::set<std::string> collected;  // the finds taken (their keys)

    bool operator==(const ProfileData&) const = default;
};

class Profile
{
public:
    static constexpr int kVersion = 1;
    static constexpr int kSlots = 10; // 0 = the player's, 1-9 = the checks'

    // Read from slot `slot`'s file (ProfilePath): nothing there is an empty profile kept at that path. The problems the
    // file had are each a Warning and stay in Problems() until the next Open.
    void Open(int slot);
    // Written whole: a temp file beside it, renamed over it. False when nothing is open, the path is refused, or the
    // write fails -- an exception on the way included (caught here: the old file stays, the temp goes).
    bool Save();
    // Written if anything changed since it was read or written, then nothing in memory.
    void Close();
    // Empty, at the same path (written by the caller).
    void Clear();

    bool IsOpen() const { return slot_ >= 0; }
    int Slot() const { return slot_; }              // -1 when nothing is open
    const std::string& Path() const { return path_; }
    bool Dirty() const { return dirty_; }
    const std::vector<std::string>& Problems() const { return problems_; }

    const ProfileData& Data() const { return data_; }
    // What changes it marks it to be written (Save, Close).
    ProfileData& Edit()
    {
        dirty_ = true;
        return data_;
    }

private:
    ProfileData data_;
    std::string path_;
    int slot_ = -1;
    bool dirty_ = false;
    std::vector<std::string> problems_;
};

// A slot's file: "data/save/player.json" for 0, "data/save/tmp_<n>.json" for 1-9 (a slot out of 0..9 is clamped).
std::string ProfilePath(int slot);
// The folder the slots live in, "data/save/" unless a check names its own (intent_regression: its slot 0 is not the
// player's). Ends with '/'.
void SetProfileFolder(const std::string& folder);

// profile.slot: the slot the next session opens (0 at start). In a session (`session` open) the session's slot stays;
// another value is a Warning that it waits for the next one.
int RequestedProfileSlot();
void RequestProfileSlot(int slot, const Profile* session);

// profile.reset: the session's profile emptied and written; outside a session (`session` null) the file of the slot
// profile.slot names, written empty. On slot 0 -- the player's -- it refuses: an Error naming the slot, the file as it was.
bool ResetProfile(Profile* session);
// profile.grant: coins into the session's profile, written (a check's, never Shipping's). Outside a session or on slot 0:
// refused, an Error. The coins stay >= 0.
bool GrantProfileCoins(Profile* session, std::int64_t coins);

// get_readouts' "profile" block: the session's slot and path (or the slot profile.slot names when none is open), what
// the profile holds.
std::string ProfileReadoutJson(const Profile& profile);

// As a system of the play session: game::ProfileSystem (PlayWorld.h).
} // namespace game
