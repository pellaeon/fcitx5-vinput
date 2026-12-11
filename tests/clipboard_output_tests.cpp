#include <cstdlib>
#include <exception>
#include <fcitx-config/rawconfig.h>
#include <fcitx-utils/event.h>
#include <fcitx-utils/key.h>
#include <fcitx-utils/keysymgen.h>
#include <fcitx/event.h>
#include <fcitx/inputcontext.h>
#include <fcitx/inputcontextmanager.h>
#include <fcitx/instance.h>
#include <filesystem>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include "common/asr/recognition_result.h"
#include "common/config/vinput_config.h"
#include "common/dbus/dbus_interface.h"
#include "common/utils/clipboard_utils.h"

#include "core/vinput.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

struct ClipboardSpy {
  std::mutex mutex;
  std::vector<std::string> texts;
  bool succeeds = true;
};

ClipboardSpy& Spy() {
  static ClipboardSpy spy;
  return spy;
}

std::vector<std::string> CopiedTexts() {
  auto& spy = Spy();
  const std::lock_guard lock(spy.mutex);
  return spy.texts;
}

void ResetSpy(bool succeeds = true) {
  auto& spy = Spy();
  const std::lock_guard lock(spy.mutex);
  spy.texts.clear();
  spy.succeeds = succeeds;
}

class TestInputContext : public fcitx::InputContext {
public:
  explicit TestInputContext(fcitx::Instance& instance)
      : fcitx::InputContext(instance.inputContextManager()) {
    created();
  }
  TestInputContext(const TestInputContext&) = delete;
  TestInputContext& operator=(const TestInputContext&) = delete;
  TestInputContext(TestInputContext&&) = delete;
  TestInputContext& operator=(TestInputContext&&) = delete;
  ~TestInputContext() override { destroy(); }
  [[nodiscard]] const char* frontend() const override { return "test"; }

  std::vector<std::string> commits;

protected:
  void commitStringImpl(const std::string& text) override { commits.push_back(text); }
  void deleteSurroundingTextImpl(int, unsigned int) override {}
  void forwardKeyImpl(const fcitx::ForwardKeyEvent&) override {}
  void updatePreeditImpl() override {}
};

class ScopedConfigDir {
public:
  ScopedConfigDir() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "vinput-clipboard-test-XXXXXX").string();
    const char* created = mkdtemp(pattern.data());
    Expect(created != nullptr, "cannot create isolated test configuration");
    dir_ = created;
    Expect(setenv("XDG_CONFIG_HOME", (dir_ / "config").c_str(), 1) == 0 &&
               setenv("XDG_CACHE_HOME", (dir_ / "cache").c_str(), 1) == 0 &&
               setenv("XDG_DATA_HOME", (dir_ / "data").c_str(), 1) == 0,
           "cannot isolate test environment");
  }
  ScopedConfigDir(const ScopedConfigDir&) = delete;
  ScopedConfigDir& operator=(const ScopedConfigDir&) = delete;
  ScopedConfigDir(ScopedConfigDir&&) = delete;
  ScopedConfigDir& operator=(ScopedConfigDir&&) = delete;
  ~ScopedConfigDir() {
    std::error_code error;
    std::filesystem::remove_all(dir_, error);
  }

private:
  std::filesystem::path dir_;
};

std::string Result(const std::string& text,
                   const std::string& source = vinput::result::kSourceRaw) {
  return vinput::result::Serialize({.commitText = text, .candidates = {{text, source}}});
}

} // namespace

namespace vinput::clipboard {

// Link this spy instead of invoking a real desktop clipboard helper.
bool CopyToClipboard(const std::string& text, std::string* error) {
  auto& spy = Spy();
  const std::lock_guard lock(spy.mutex);
  spy.texts.push_back(text);
  if (error != nullptr) {
    *error = spy.succeeds ? "" : "Clipboard helper unavailable.";
  }
  return spy.succeeds;
}

} // namespace vinput::clipboard

struct VinputEngineTestAccess {
  static bool SettleClipboard(VinputEngine& engine) {
    engine.clipboard_event_.reset();
    return !engine.clipboard_job_.valid() || engine.clipboard_job_.get();
  }

  static bool ClipboardTimerEnabled(const VinputEngine& engine) {
    return engine.clipboard_event_ && engine.clipboard_event_->isEnabled();
  }

  static bool ClipboardJobComplete(const VinputEngine& engine) {
    return !engine.clipboard_job_.valid() && !ClipboardTimerEnabled(engine);
  }

  static void Reset(VinputEngine& engine, TestInputContext& ic) {
    Expect(SettleClipboard(engine), "previous clipboard job failed");
    engine.finishFrontendSession(&ic);
    engine.hideResultMenu();
    engine.clipboard_output_pending_ = false;
    engine.discard_clipboard_result_ = false;
    engine.pending_suppressed_commit_text_.reset();
    engine.max_context_lines_ = 0;
    engine.last_known_daemon_status_ = vinput::dbus::kStatusIdle;
    engine.last_trigger_time_ = {};
    engine.daemon_sync_blocked_until_ = {};
    engine.held_role_ = VinputEngine::HotkeyRole::None;
    engine.held_key_sym_.reset();
    engine.pending_postprocessing_release_.reset();
    ic.commits.clear();
    ResetSpy();
  }

  static void Begin(VinputEngine& engine, TestInputContext& ic, bool clipboard) {
    Reset(engine, ic);
    engine.clipboard_output_pending_ = clipboard;
    engine.enterRecordingState(&ic, fcitx::Key(FcitxKey_F9), false);
    engine.last_known_daemon_status_ = vinput::dbus::kStatusRecording;
  }

  static void Deliver(VinputEngine& engine, const std::string& result) {
    engine.handleRecognitionResult(result);
  }

  static void PresentationReset(VinputEngine& engine, TestInputContext& ic) {
    engine.finishFrontendSession(&ic);
  }

  static void BeginPostprocessing(VinputEngine& engine, TestInputContext& ic) {
    engine.enterBusyState(&ic, false, "Processing", true, true);
    engine.last_known_daemon_status_ = vinput::dbus::kStatusPostprocessing;
  }

  static void BeginInference(VinputEngine& engine, TestInputContext& ic) {
    engine.enterBusyState(&ic, false, "Recognizing", false, true);
    engine.last_known_daemon_status_ = vinput::dbus::kStatusInferring;
  }

  static void RememberInputContext(VinputEngine& engine, TestInputContext& ic) {
    engine.rememberInputContext(&ic);
  }

  static void ObserveIdle(VinputEngine& engine) {
    engine.applyDaemonStatusLocally(vinput::dbus::kStatusIdle);
  }

  static bool ClipboardPending(const VinputEngine& engine) {
    return engine.clipboard_output_pending_;
  }

  static bool ClipboardMenu(const VinputEngine& engine) {
    return engine.result_menu_visible_ && engine.result_copy_to_clipboard_;
  }

  static bool ClipboardMenuDestination(const VinputEngine& engine) {
    return engine.result_copy_to_clipboard_;
  }

  static void Cancel(VinputEngine& engine) { engine.callCancelOperation(false); }

  static void SetSuppressedCommit(VinputEngine& engine, const std::string& text) {
    engine.pending_suppressed_commit_text_ = text;
  }

  static bool HasSuppressedCommit(const VinputEngine& engine, const std::string& text) {
    return engine.pending_suppressed_commit_text_ == text;
  }

  static void ForgetInputContexts(VinputEngine& engine, TestInputContext& ic) {
    PresentationReset(engine, ic);
    engine.last_active_ic_ = nullptr;
    engine.status_ic_ = nullptr;
  }
};

namespace {

void TestFinalAndCandidateOutputs(VinputEngine& engine, TestInputContext& ic) {
  VinputEngineTestAccess::Begin(engine, ic, false);
  VinputEngineTestAccess::Deliver(engine, Result("normal insertion"));
  Expect(ic.commits == std::vector<std::string>{"normal insertion"},
         "normal Trigger must still commit its final result");
  Expect(CopiedTexts().empty(), "normal Trigger must not copy to clipboard");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::SetSuppressedCommit(engine, "unrelated pending commit");
  VinputEngineTestAccess::Deliver(engine,
                                  Result("Final processed text", vinput::result::kSourceLlm));
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "clipboard job should succeed");
  Expect(CopiedTexts() == std::vector<std::string>{"Final processed text"},
         "clipboard Trigger must copy the same final processed text as Trigger");
  Expect(ic.commits.empty(), "clipboard output must never commit text to the application");
  Expect(VinputEngineTestAccess::HasSuppressedCommit(engine, "unrelated pending commit"),
         "copying must not arm or overwrite commit-context suppression");
  Expect(!VinputEngineTestAccess::ClipboardPending(engine),
         "delivering a final result must consume the clipboard destination");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::SetSuppressedCommit(engine, "unrelated candidate commit");
  const vinput::result::Payload choices{
      .commitText = "Rewritten candidate",
      .candidates = {{"Raw transcript", vinput::result::kSourceRaw},
                     {"Rewritten candidate", vinput::result::kSourceLlm}}};
  VinputEngineTestAccess::Deliver(engine, vinput::result::Serialize(choices));
  Expect(VinputEngineTestAccess::ClipboardMenu(engine),
         "candidate menu must retain clipboard destination after the session ends");
  Expect(CopiedTexts().empty() && ic.commits.empty(),
         "candidate output must wait for the user's selection");
  engine.selectResultCandidate(1, &ic);
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "selected candidate copy should succeed");
  Expect(CopiedTexts() == std::vector<std::string>{"Rewritten candidate"} && ic.commits.empty(),
         "the selected processed candidate must be copied without insertion");
  Expect(VinputEngineTestAccess::HasSuppressedCommit(engine, "unrelated candidate commit"),
         "copying a selected candidate must not overwrite commit-context suppression");
  Expect(!VinputEngineTestAccess::ClipboardMenuDestination(engine),
         "candidate selection must reset its clipboard menu destination");

  VinputEngineTestAccess::Begin(engine, ic, false);
  VinputEngineTestAccess::Deliver(engine, vinput::result::Serialize(choices));
  engine.selectResultCandidate(0, &ic);
  Expect(ic.commits == std::vector<std::string>{"Raw transcript"} && CopiedTexts().empty(),
         "a later normal candidate selection must insert instead of inheriting clipboard output");
}

void TestFrontendLifecycle(fcitx::Instance& instance, VinputEngine& engine, TestInputContext& ic) {
  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::PresentationReset(engine, ic);
  Expect(VinputEngineTestAccess::ClipboardPending(engine),
         "error presentation reset must preserve the pending clipboard destination");
  VinputEngineTestAccess::Deliver(engine, Result("Fallback transcript"));
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "fallback copy should succeed");
  Expect(CopiedTexts() == std::vector<std::string>{"Fallback transcript"} && ic.commits.empty(),
         "a fallback result after an error must not become application input");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::BeginPostprocessing(engine, ic);
  fcitx::KeyEvent use_raw(&ic, fcitx::Key(FcitxKey_Return), false);
  engine.handleKeyEvent(use_raw);
  Expect(use_raw.filtered() && use_raw.accepted(), "Enter during processing must be consumed");
  Expect(VinputEngineTestAccess::ClipboardPending(engine),
         "requesting raw text must preserve its clipboard destination");
  VinputEngineTestAccess::Deliver(engine, Result("Raw text chosen with Enter"));
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "raw copy should succeed");
  Expect(CopiedTexts() == std::vector<std::string>{"Raw text chosen with Enter"} &&
             ic.commits.empty(),
         "Enter-to-use-raw must copy rather than insert the raw result");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::Cancel(engine);
  Expect(!VinputEngineTestAccess::ClipboardPending(engine),
         "discarding an operation must clear its clipboard destination");
  VinputEngineTestAccess::PresentationReset(engine, ic);
  VinputEngineTestAccess::Deliver(engine, Result("Queued result from cancelled recording"));
  Expect(ic.commits.empty() && CopiedTexts().empty(),
         "a queued result from a cancelled clipboard recording must be discarded");
  VinputEngineTestAccess::ObserveIdle(engine);
  VinputEngineTestAccess::Begin(engine, ic, false);
  VinputEngineTestAccess::Deliver(engine, Result("Normal result after cancellation"));
  Expect(ic.commits == std::vector<std::string>{"Normal result after cancellation"} &&
             CopiedTexts().empty(),
         "a cancelled clipboard operation must not affect the next normal result");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::ForgetInputContexts(engine, ic);
  VinputEngineTestAccess::Deliver(engine, Result("Late transcript without an input context"));
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "late clipboard job should succeed");
  Expect(CopiedTexts() == std::vector<std::string>{"Late transcript without an input context"} &&
             ic.commits.empty(),
         "clipboard output must work without a surviving input context");

  auto destroyed_ic = std::make_unique<TestInputContext>(instance);
  VinputEngineTestAccess::Begin(engine, *destroyed_ic, true);
  VinputEngineTestAccess::BeginInference(engine, *destroyed_ic);
  destroyed_ic.reset();
  VinputEngineTestAccess::RememberInputContext(engine, ic);
  VinputEngineTestAccess::Deliver(engine, Result("Result from the closed application"));
  Expect(VinputEngineTestAccess::SettleClipboard(engine), "closed-context copy should succeed");
  Expect(
      CopiedTexts() == std::vector<std::string>{"Result from the closed application"} &&
          ic.commits.empty(),
      "destroying an input context during inference must not redirect insertion into another app");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::ForgetInputContexts(engine, ic);
  VinputEngineTestAccess::ObserveIdle(engine);
  Expect(!VinputEngineTestAccess::ClipboardPending(engine),
         "terminal Idle must clear the clipboard destination even without an input context");

  VinputEngineTestAccess::Begin(engine, ic, true);
  VinputEngineTestAccess::Deliver(engine, vinput::result::Serialize({}));
  Expect(!VinputEngineTestAccess::ClipboardPending(engine) && CopiedTexts().empty() &&
             ic.commits.empty(),
         "an empty result must consume its destination without changing clipboard or application");

  VinputEngineTestAccess::Begin(engine, ic, true);
  ResetSpy(false);
  VinputEngineTestAccess::Deliver(engine, Result("Copy failure"));
  Expect(!VinputEngineTestAccess::SettleClipboard(engine), "clipboard failure must be propagated");
  Expect(ic.commits.empty(), "clipboard failure must never fall back to inserting text");
}

void TestClipboardHotkeys(VinputEngine& engine, TestInputContext& ic) {
  const VinputConfig defaults;
  Expect(defaults.clipboardTriggerKeys.value().empty(),
         "clipboard Trigger must be unassigned by default");

  for (const std::string mode : {"Tap", "Hold", "Both"}) {
    VinputEngineTestAccess::Reset(engine, ic);
    fcitx::RawConfig config;
    config.setValueByPath("ClipboardTriggerKey/0", "F9");
    config.setValueByPath("TriggerMode", mode);
    engine.setConfig(config);
    fcitx::KeyEvent press(&ic, fcitx::Key(FcitxKey_F9), false);
    engine.handleKeyEvent(press);
    Expect(press.filtered() && press.accepted(),
           mode + " clipboard Trigger press must be consumed");
    fcitx::KeyEvent release(&ic, fcitx::Key(FcitxKey_F9), true);
    engine.handleKeyEvent(release);
    Expect(release.filtered() && release.accepted(),
           mode + " clipboard Trigger release must be consumed");
    Expect(ic.commits.empty(), "clipboard hotkey must not insert text when daemon is unavailable");
    Expect(!VinputEngineTestAccess::ClipboardPending(engine),
           "failed recording start must clear the clipboard destination");
  }
}

void RunAllTests() {
  char arg0[] = "vinput-clipboard-test";
  char arg1[] = "--disable=all";
  char* argv[] = {arg0, arg1, nullptr};
  fcitx::Instance instance(2, argv);
  TestInputContext ic(instance);
  VinputEngine engine(&instance);

  TestFinalAndCandidateOutputs(engine, ic);
  TestFrontendLifecycle(instance, engine, ic);
  TestClipboardHotkeys(engine, ic);
}

void TestEventLoopClipboardCompletion(bool succeeds) {
  char arg0[] = "vinput-clipboard-event-loop-test";
  char arg1[] = "--disable=all";
  char* argv[] = {arg0, arg1, nullptr};
  fcitx::Instance instance(2, argv);
  TestInputContext ic(instance);
  VinputEngine engine(&instance);
  VinputEngineTestAccess::Begin(engine, ic, true);
  ResetSpy(succeeds);
  VinputEngineTestAccess::Deliver(engine, Result("Event-loop clipboard result"));
  Expect(VinputEngineTestAccess::ClipboardTimerEnabled(engine),
         "copying must schedule an event-loop completion callback");

  bool watchdog_fired = false;
  bool clipboard_finished = false;
  auto watchdog = instance.eventLoop().addTimeEvent(
      CLOCK_MONOTONIC, fcitx::now(CLOCK_MONOTONIC) + 200 * 1000, 0, [&](auto* event, uint64_t) {
        watchdog_fired = true;
        clipboard_finished = VinputEngineTestAccess::ClipboardJobComplete(engine);
        event->setEnabled(false);
        instance.eventLoop().exit();
        return true;
      });
  Expect(instance.eventLoop().exec(),
         "clipboard completion must not terminate the event loop with an error");
  Expect(watchdog_fired, "the event loop must continue running until explicitly stopped");
  Expect(clipboard_finished, "clipboard completion must consume its future and stop its timer");
  Expect(CopiedTexts() == std::vector<std::string>{"Event-loop clipboard result"},
         "the clipboard helper must run exactly once through event-loop completion");
  Expect(ic.commits.empty(), "event-loop clipboard completion must not insert text");
}

} // namespace

int main() {
  try {
    const ScopedConfigDir sandbox;
    RunAllTests();
    TestEventLoopClipboardCompletion(true);
    TestEventLoopClipboardCompletion(false);
    std::cout << "All clipboard output tests passed.\n";
  } catch (const std::exception& error) {
    std::cerr << "TEST FAILED: " << error.what() << '\n';
    return 1;
  }
  return 0;
}
