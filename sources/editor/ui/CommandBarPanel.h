#pragma once
#if WITH_EDITOR

#include <atomic>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "editor/intent/EditorActionRegistry.h"
#include "editor/intent/EditorIntent.h"
#include "editor/intent/EditorIntentResolver.h"
#include "editor/intent/EditorIntentSource.h"
#include "editor/intent/EditorMcpServer.h"
#include "editor/intent/LlmIntentSource.h"

struct EditorContext;
class AssetRegistry;
class EditorCommandStack;
class EditorExtensionRegistry;
class IEditorIntentSource;

// Type a phrase, see exactly what it would do, then press the button
// (docs/editor_llm_plan.md, E6). The panel owns no editing logic of its own: it asks
// the intent sources for an EditorIntent, asks the resolver what that intent reaches,
// and hands the result to the shared action dispatcher. Everything it can do is
// reachable from the menus too -- what it adds is saying it in one line.
class CommandBarPanel
{
public:
    CommandBarPanel();
    ~CommandBarPanel();

    // `buryDepthPercent` comes from Level Editor > Placement, so a phrase and the End
    // key bury by the same amount instead of two settings drifting apart.
    void Draw(EditorContext& ctx,
        EditorCommandStack& commandStack,
        const AssetRegistry& assets,
        const EditorExtensionRegistry& extensions,
        float buryDepthPercent,
        bool* open);

    // True when at least one intent source can answer. When this is false the editor
    // does not register the panel at all: a command bar that parses nothing is an
    // inert control, and an inert control lies about what the editor can do (E8).
    bool AnySourceAvailable() const;

    // The level changed: any per-level grammar and prompt must be rebuilt.
    void OnLevelChanged();

    // --- headless (`--intent=<phrase>`) ---------------------------------------------
    // The same pipeline the panel drives, without the panel. Submit once, then poll each
    // frame until it settles; the verdict is a sentence describing what was understood and
    // what it reaches. `execute` runs it, otherwise it is a dry run.
    enum class HeadlessState { Idle, Pending, Done };
    // Fill the bar with a phrase and parse it, exactly as if it had been typed and Enter
    // pressed. Used by the chat panel when the model decides a message was an edit rather
    // than a question. NOT headless: the preview appears and waits to be confirmed, which
    // is the difference between handing something over and doing it behind someone's back.
    // Phrase history, for the editor to persist alongside the rest of the panel state.
    // Newest last. `TakeHistoryDirty` reports (and clears) whether it changed since the
    // last save, so the state file is not rewritten every frame.
    const std::vector<std::string>& PhraseHistory() const { return phraseHistory_; }
    void SetPhraseHistory(std::vector<std::string> history);
    bool TakeHistoryDirty();
    // True once after the model settings were edited, so the editor knows to save them.
    bool TakeModelSettingsDirty();

    void SubmitPhrase(const EditorActionContext& actionCtx,
        const std::string& phrase,
        float buryDepthPercent);

    // Is a preview sitting there waiting for someone to press Run? True only for an edit
    // that has resolved and is allowed to run.
    bool PreviewAwaitsRun() const;
    // Press it. Exactly what the Run button does, through the same call -- the harness must
    // not have a private way of executing, or it would be testing a path nobody ships.
    void RunPendingPreview(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack);
    // The box's last outcome line, as the panel shows it (MCP model {status}, architecture plan R17.5).
    const std::string& StatusText() const { return status_; }

    void BeginHeadless(const EditorActionContext& actionCtx,
        const std::string& phrase,
        float buryDepthPercent);
    HeadlessState PollHeadless(const EditorActionContext& actionCtx,
        EditorCommandStack& commandStack,
        bool execute,
        std::string& outVerdict);

    // The chat panel talks to the SAME model and the same server. One 38 GB load, one
    // job-owned process, one idle timer.
    LlmIntentSource& Model() { return *model_; }

    const LlmIntentSettings& ModelSettings() const;
    void SetModelSettings(const LlmIntentSettings& settings);

    // Claude Code's calls, run on the frame thread. Called by the editor EVERY frame, not
    // from Draw: a panel that is closed must not leave a caller waiting a minute for nothing.
    void ServiceMcp(const EditorActionContext& actionCtx, EditorCommandStack& commandStack);

private:
    // Claude Code driving the editor (EditorMcpServer). Started and stopped by the settings,
    // shown in its own fold, and its edits land in this panel's transcript as they happen.
    editormcp::Server mcp_;
    std::string mcpError_;
    void ApplyMcpSettings(const LlmIntentSettings& settings);
    void DrawMcpSettings();

    void Begin(const EditorActionContext& actionCtx, float buryDepthPercent);
    void PollSources(const EditorActionContext& actionCtx);
    void FinishIntent(const EditorActionContext& actionCtx);
    void ClearResult();
    void RememberPhrase(const std::string& phrase);
    // Record what came back. `phrase` empty attaches the line to the newest exchange, which
    // is how a preview later becomes "ran" without becoming a second entry.
    struct Exchange
    {
        std::string phrase;
        std::string verdict;
        // Colour-coded by outcome, because at a glance the difference between "ran" and
        // "cannot run" matters more than the words.
        enum class Kind { Ran, Preview, Refused, Failed, Asked, Said } kind = Kind::Preview;
        // A prose answer's reasoning block, shown folded. Kept apart from the answer
        // because it is most of the tokens and none of the point.
        std::string thinking;
        // A phrase the model says the editor COULD carry out. It sits on a button beside
        // the sentence that offered it; pressing it submits the phrase the ordinary way,
        // through the grammar and the preview. Nothing here runs anything by itself.
        std::string offer;
        // Who said the phrase. Everything was "you" until Claude Code could edit the level
        // too, and its calls then appeared under the person's name. LAST, so the existing
        // brace-initialisations of {phrase, verdict, kind} still mean what they say.
        std::string speaker = "you";
    };
    void RecordOutcome(const std::string& verdict, Exchange::Kind kind);
    // Up/Down while the box has focus. Returns true when it changed the text, so the caller
    // knows to move the caret to the end rather than leaving it mid-phrase.
    bool WalkHistory(int direction);
    void ClearThread();
    void DrawSettings();
    // R25: its parts, each moved verbatim out of it.
    void DrawModelAnswerSettings();
    void DrawModelServerSettings(LlmIntentSettings& settings, bool& changed);

    std::vector<std::unique_ptr<IEditorIntentSource>> sources_;
    LlmIntentSource* model_ = nullptr;   // owned by sources_, kept for the settings UI

    // Grows as it is typed into (editorui::InputText). 512 bytes was about 250 Cyrillic
    // characters, and a phrase naming several assets and a spatial filter reaches that.
    std::string input_;
    // The exchange, as it happened: what was typed and what came back. The bar used to show
    // only the newest result, so the answer to the previous phrase vanished the moment the
    // next one was typed -- and with a preview that needs confirming, the thing you were
    // deciding about disappeared as soon as you asked anything else.
    std::vector<Exchange> transcript_;
    bool transcriptScrollToBottom_ = false;
    // Everything typed here, newest LAST, deduplicated against the previous entry and
    // capped. Walked with Up/Down in the box the way a shell's history is, and persisted in
    // editor_state.json -- a phrase that took three tries to word is worth more than the
    // session it was worded in, and retyping it from memory is where the wording drifts.
    std::vector<std::string> phraseHistory_;
    // Where Up/Down currently is. Size() means "at the live line, below the history".
    std::size_t historyCursor_ = 0;
    // What was in the box before Up was first pressed, so Down all the way back restores it
    // instead of losing a half-typed phrase.
    std::string historyDraft_;
    bool historyDirty_ = false;
    std::string phrase_;
    // What the model is actually sent, which is the typed phrase for the first turn and the
    // EDITOR'S ANSWER for every query turn after it. Kept apart from `phrase_` because the
    // panel, the log and the phrase history all mean the thing the person typed, and a
    // query round would otherwise rewrite the record of what was asked for.
    std::string sendPhrase_;
    // The exchanges that led to the phrase being typed now. Non-empty after the model
    // answered `unclear` -- it asked which palms, and this is where the answer goes so the
    // whole request does not have to be retyped -- and during a query round, where it
    // carries the question the model asked and the answer it got. Cleared when a command
    // lands.
    std::vector<IntentTurn> history_;
    // Extra model turns spent on the phrase currently being worked on -- questions to the
    // editor AND second attempts after the editor refused a command. ONE budget for both,
    // because the number the designer feels is how long they waited, not what the editor
    // spent the time on.
    //
    // CAPPED, AND THE CAP IS THE POINT. Each round costs a whole generation -- seconds
    // watching a greyed-out box -- so a model that asks, asks again, and asks a third time
    // has stopped being useful whatever it eventually answers. Three is enough for "how big
    // is it, where is the water, now place it" and short enough that a loop cannot run away.
    int assistRounds_ = 0;
    static constexpr int kMaxAssistRounds = 3;

    // --- the conversation half ------------------------------------------------------
    // There used to be a second window for this, and a person had to know which box to
    // type into. The model decides now (EditorIntentKind::Chat), so both kinds of thing
    // arrive in one place and leave in one transcript.
    void PollConversation(const EditorActionContext& actionCtx);
    void BeginConversationTurn(const EditorActionContext& actionCtx);
    // A lookup round's end, once its files were read (toolJob_): logged, remembered, and the next turn asked.
    void FinishToolRound(const EditorActionContext& actionCtx, const std::string& toolReport, const std::string& answer);

    // True while a prose answer is streaming in.
    bool inConversation_ = false;
    // THE SESSION. Every phrase typed into this box and what came of it -- the model's own
    // answer, and then what the editor actually did with it. Both paths read it and both
    // paths write to it, so there is ONE memory of the session rather than one per code
    // path.
    //
    // It used to be the chat's alone, and commands were invisible to it. The model grouped
    // 222 palms, was asked twelve seconds later what it had done, and answered "я пока
    // ничего не делал, это самое первое сообщение в нашей сессии" -- true of what it could
    // see, and false about the world. `history_` is still separate and still short: it is
    // the back-and-forth WITHIN one command, and it is cleared when that command lands.
    std::vector<IntentTurn> conversation_;

    // Fold one completed phrase into the session memory: what was asked, what the model
    // said, and the editor's verdict attached to the model's own turn -- which is where a
    // consequence belongs, since it is a consequence of what the model chose.
    void RememberTurn(const std::string& phrase,
        const std::string& modelAnswer,
        const std::string& editorDid);

    // What the model is sent as prior turns: the session, then the back-and-forth inside
    // the command being worked on right now. The command path used to get only the second
    // half, so "и удали их" after a successful select had nothing to refer to.
    std::vector<IntentTurn> ThreadForModel() const;

    // Fold the older part of the session into a list of what the editor actually did, once
    // the session gets long. No model turn is spent on it -- see the definition.
    void CompactSession();
    std::size_t SessionChars() const;
    // Where CompactSession starts folding. Named here rather than buried in that function
    // because the stats line reports the distance to it, and a budget somebody is watching
    // a countdown against must be the same number the countdown ends at.
    // The CEILING, used when nothing has been measured yet. The real budget is whatever the
    // context has spare, which SessionBudgetChars works out from the last request.
    static constexpr std::size_t kSessionCompactAtChars = 24000;
    // Characters per token, for turning a token budget back into the units the session is
    // stored in. Deliberately LOW: mixed Russian and English runs about three, and erring
    // low compacts a turn early instead of discovering the overflow as a 400 from the
    // server mid-sentence. An earlier setting called `charsPerTokenEstimate` was deleted
    // for being unused -- this is the one place that genuinely needs the conversion, and it
    // converts a measured token count rather than replacing one.
    static constexpr std::size_t kCharsPerTokenGuess = 3;
    std::size_t SessionBudgetChars() const;

    // The .gguf files sitting beside the current model, for the picker in the settings.
    struct ModelChoice
    {
        std::string path;
        std::string label;   // file name and size, which is what decides whether it fits
    };
    std::vector<ModelChoice> modelChoices_;
    void RefreshModelChoices(const std::string& current);
    static std::string ModelLabelFor(const std::string& path);

    // ONE LINE, EVERYTHING THE MODEL COSTS. Written to the session log on a slow beat while
    // the server is up: video memory for the editor and for the model separately, how much
    // of the context the last request actually used, and how far the remembered session is
    // from being compacted. All measured -- the VRAM from NVML, the tokens from the server's
    // own timings -- because every one of these numbers was guessed at least once today and
    // the guess was wrong every time.
    void LogModelStats();
    double nextStatsLogSec_ = 0.0;

    // ONE MEMORY PER LEVEL. Every remembered turn names objects, counts and groups that
    // belong to the level that was open; carried into another one they are wrong with the
    // confidence of something the model watched happen. But throwing them away on a level
    // switch is wrong too -- come back to the atoll and it should still know what was done
    // there. So each level keeps its own, and switching swaps rather than forgets.
    std::map<std::string, std::vector<IntentTurn>> sessionsByLevel_;
    std::string sessionLevel_;
    // Swap `conversation_` for the one belonging to `levelPath`, stashing what is there.
    void SwitchSessionTo(const std::string& levelPath);
    // Which level's memory changed and has not been written yet. ONE LEVEL, not a flag:
    // each level's memory is its own file, and a phrase typed about the atoll is no reason
    // to rewrite what was remembered about every other level.
    std::string dirtySessionLevel_;

public:
    // The per-level memories, for the editor to persist and restore -- one file per level,
    // in its own folder. They are the reason "и что ты сделал?" is answerable after a
    // restart and not only within one run.
    const std::vector<IntentTurn>* SessionFor(const std::string& levelPath);
    void SetSession(const std::string& levelPath, std::vector<IntentTurn> turns);
    // The level whose memory needs writing, or empty. Clears it.
    std::string TakeDirtySessionLevel();

private:

    // Search rounds spent on the prose turn being answered now.
    // One retry when the prose turn answers with a JSON verdict instead of a sentence.
    int verdictRetries_ = 0;
    // Something in the model settings changed and has not been written to disk. There was
    // no such flag and no writer: `SaveIntentModelSettings` existed in the controller and
    // was never once called, so every change made in this panel -- endpoint, GPU layers,
    // answer budget -- lived until the editor closed and then did not.
    bool modelSettingsDirty_ = false;
    // When the current wait started, so the status line can say how long it has been. With
    // reasoning on a command turn runs ten to fifteen seconds, and a motionless line for
    // that long reads as a hang.
    double waitingSinceSec_ = 0.0;
    int conversationTools_ = 0;
    static constexpr int kMaxConversationTools = 3;
    // A round of the chat's lookups running on a worker (docs/architecture_review_plan.md M9): the TOOL lines were planned
    // and `scene` answered in the frame, grep / read / ls run off it. Shared with the task, so a panel reset or a closed
    // editor only drops its end; `toolAnswer_` is the model's answer that asked for them, remembered when they land.
    struct ToolJob
    {
        std::atomic<bool> done{ false };
        std::string report;
    };
    std::shared_ptr<ToolJob> toolJob_;
    std::string toolAnswer_;
    std::size_t lastPartialSize_ = 0;
    // An offer the person pressed, waiting to be submitted at the top of the next frame.
    std::string pendingOffer_;
    // Index into sources_ of the one currently being asked. Sources are tried in cost
    // order, so this walks forward as cheaper ones decline (E7).
    std::size_t activeSource_ = 0;
    bool waiting_ = false;

    EditorIntent intent_;
    EditorIntentPreview preview_;
    std::string status_;
    std::string whyNot_;
    float buryDepthPercent_ = 1.0f;
    bool hasResult_ = false;
    bool focusInput_ = false;
    bool headless_ = false;
    bool showSettings_ = false;
    char modelPathBuffer_[512] = {};
    char serverExeBuffer_[512] = {};
    char endpointBuffer_[128] = {};
};

#endif // WITH_EDITOR
