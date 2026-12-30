#include "test_support.h"

#include <gui/ui_dispatcher.h>
#include <gui/ui_timer.h>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
    using namespace std::chrono_literals;
    using test_support::expect;
    using Clock = gui::UiDispatcher::Clock;

    Clock::time_point testTime;
    Clock::time_point testNow() { return testTime; }

    void checkThreadAndOrdering() {
        gui::UiDispatcher dispatcher;
        dispatcher.open();
        std::vector<int> executed;
        bool posted = false;
        bool reposted = false;
        bool ranOnUiThread = false;
        std::thread worker([&] {
            posted = dispatcher.post([&] {
                ranOnUiThread = dispatcher.isUiThread();
                executed.push_back(1);
                reposted = dispatcher.post([&] { executed.push_back(3); });
            });
            dispatcher.drain();
        });
        worker.join();
        expect(posted, "worker could not queue a task");
        expect(executed.empty(), "worker was able to drain the UI queue");
        expect(dispatcher.post([&] { executed.push_back(2); }), "UI could not queue a task");
        expect(executed.empty(), "post ran inline on the UI thread");

        dispatcher.drain(256, 1s);
        expect(ranOnUiThread, "task ran on the wrong thread");
        expect(reposted, "running task could not post follow-up work");
        expect(executed == std::vector<int>{1, 2}, "first batch did not preserve its FIFO boundary");
        dispatcher.drain(256, 1s);
        expect(executed == std::vector<int>{1, 2, 3}, "next batch did not run the follow-up task");
    }

    void checkCapacityAndShutdown() {
        gui::UiDispatcher dispatcher(testNow);
        expect(!dispatcher.post([] {}), "closed dispatcher accepted work before startup");
        dispatcher.open();
        expect(!dispatcher.post({}), "dispatcher accepted an empty task");

        int ran = 0;
        expect(dispatcher.post([] { throw std::runtime_error("test task failure"); }), "could not post failing task");
        expect(dispatcher.post([] { throw 42; }), "could not post task with a non-standard exception");
        for (std::size_t i = 2; i < gui::UiDispatcher::kMaxPendingTasks; ++i) {
            expect(dispatcher.post([&] { ++ran; }), "queue filled early");
        }
        expect(!dispatcher.post([] {}), "full dispatcher accepted extra work");
        expect(!dispatcher.post([] {}), "full dispatcher accepted a repeated post");
        dispatcher.drain(3, 1s);
        expect(ran == 1, "drain exceeded its budget or stopped after an exception");
        auto stats = dispatcher.diagnostics().value();
        expect(stats.highWaterMark == gui::UiDispatcher::kMaxPendingTasks, "queue peak was not recorded");
        expect(stats.rejected == 4 && stats.failed == 2 && stats.completed == 1, "wrong task counts");
        expect(stats.loggedFailures == 1, "second failure within the log interval was logged");

        const auto oldGeneration = dispatcher.generation();
        dispatcher.close();
        dispatcher.drain();
        expect(ran == 1, "work ran after close");
        expect(!dispatcher.post([] {}), "closed dispatcher accepted work after shutdown");

        dispatcher.open();
        expect(!dispatcher.post([] {}, oldGeneration), "reopened dispatcher accepted an old completion");
        expect(dispatcher.diagnostics().value().discarded == gui::UiDispatcher::kMaxPendingTasks - 3,
               "closed dispatcher did not record discarded work");
        dispatcher.setPostingEnabled(false);
        expect(dispatcher.isUiThread() && !dispatcher.post([] {}), "suspension did not reject posts while retaining the UI owner");
        dispatcher.setPostingEnabled(true);
        expect(dispatcher.post([&] { dispatcher.close(); }), "reopened dispatcher rejected work");
        expect(dispatcher.post([&] { ++ran; }), "could not post work behind close");
        dispatcher.drain(256, 1s);
        expect(ran == 1, "close did not cancel the rest of the current batch");
    }

    void checkFailureLogLimit() {
        gui::UiDispatcher dispatcher(testNow);
        dispatcher.open();
        const auto fail = [] { throw std::runtime_error("test task failure"); };
        for (int i = 0; i < 5; ++i) { expect(dispatcher.post(fail), "could not post failing task"); }
        dispatcher.drain(256, 1s);
        auto stats = dispatcher.diagnostics().value();
        expect(stats.failed == 5 && stats.loggedFailures == 1, "failures within one interval were not limited");

        testTime += gui::UiDispatcher::kLogInterval - 1ms;
        expect(dispatcher.post(fail), "could not post failing task");
        dispatcher.drain(256, 1s);
        expect(dispatcher.diagnostics().value().loggedFailures == 1, "failure logged before the interval ended");

        testTime += 1ms;
        expect(dispatcher.post(fail), "could not post failing task");
        dispatcher.drain(256, 1s);
        stats = dispatcher.diagnostics().value();
        expect(stats.failed == 7 && stats.loggedFailures == 2, "failure after the interval was not logged");
    }

    void checkTimeBudget() {
        gui::UiDispatcher dispatcher(testNow);
        dispatcher.open();
        std::vector<int> executed;
        expect(dispatcher.post([&] {
            executed.push_back(1);
            testTime += 2ms;
            (void)dispatcher.post([&] { executed.push_back(3); });
        }), "could not post slow task");
        expect(dispatcher.post([&] { executed.push_back(2); }), "could not post second task");
        testTime += 4ms;

        expect(dispatcher.drain(), "drain did not report the work left after a budget yield");
        expect(executed == std::vector<int>{1}, "pump started another task after its wall-clock budget");
        auto stats = dispatcher.diagnostics().value();
        expect(stats.budgetYields == 1 && stats.pending == 2, "remaining work was not recorded");
        expect(stats.lastDrain == 2ms && stats.maxTask == 2ms, "incorrect execution timings");
        expect(stats.maxQueueDelay == 4ms && stats.oldestQueuedAge == 6ms, "incorrect queue timings");

        expect(!dispatcher.drain(), "drain reported work after emptying the queue");
        expect(executed == std::vector<int>{1, 2, 3}, "budget yield changed FIFO order");
    }

    void checkWakeHandler() {
        gui::UiDispatcher dispatcher;
        dispatcher.open();
        int wakes = 0;
        bool lockFree = false;
        dispatcher.setWakeHandler([&] {
            ++wakes;
            // The handler runs outside the lock, so it can reach the dispatcher.
            lockFree = dispatcher.diagnostics().has_value();
        });

        expect(dispatcher.post([] {}), "could not post first task");
        expect(wakes == 1 && lockFree, "first post did not wake the app loop outside the lock");
        expect(dispatcher.post([] {}), "could not post second task");
        expect(wakes == 1, "post to a non-empty queue woke the app loop again");
        expect(!dispatcher.drain(256, 1s), "drain reported work after emptying the queue");

        std::thread worker([&] { (void)dispatcher.post([] {}); });
        worker.join();
        expect(wakes == 2, "post from a worker to an empty queue did not wake the app loop");
        expect(!dispatcher.drain(256, 1s), "drain reported work after emptying the queue");

        dispatcher.close();
        dispatcher.open();
        expect(dispatcher.post([] {}), "reopened dispatcher rejected work");
        expect(wakes == 2, "close did not clear the wake handler");
        dispatcher.close();
    }

    void checkDelayedTasks() {
        gui::UiDispatcher dispatcher(testNow);
        const auto begin = testTime;
        expect(!dispatcher.postAt(begin, [] {}), "closed dispatcher accepted a delayed task");
        dispatcher.open();
        expect(dispatcher.untilNextDue(250ms) == 250ms, "an idle dispatcher shortened the wait");

        std::vector<int> executed;
        const auto add = [&](Clock::duration delay, int id) {
            expect(dispatcher.postAt(begin + delay, [&executed, id] { executed.push_back(id); }), "delayed task rejected");
        };
        add(20ms, 3);
        add(10ms, 1);
        add(10ms, 2);
        add(400ms, 4);
        expect(!dispatcher.drain(256, 1s) && executed.empty(), "a delayed task ran early or counted as pending");
        expect(dispatcher.diagnostics().value().pending == 0, "a waiting task is shown as pending");
        expect(dispatcher.untilNextDue(250ms) == 10ms, "the wait does not end with the first due task");

        testTime = begin + 10ms;
        expect(dispatcher.untilNextDue(250ms) == 0ms, "the loop would block although a task is due");
        dispatcher.drain(256, 1s);
        expect(executed == std::vector<int>{1, 2}, "tasks due at the same time lost their order");
        testTime = begin + 30ms;
        dispatcher.drain(256, 1s);
        expect(executed == std::vector<int>{1, 2, 3}, "an overdue task did not run once");
        expect(dispatcher.untilNextDue(250ms) == 250ms, "the wait exceeds its limit");

        // Only another thread has to end a wait of the app loop.
        int wakes = 0;
        dispatcher.setWakeHandler([&] { ++wakes; });
        add(300ms, 5);
        expect(wakes == 0, "the app thread woke itself");
        std::thread([&] { add(200ms, 6); add(350ms, 7); }).join();
        expect(wakes == 1, "only a new earliest task should wake the app loop");

        // Modules live on when Android restarts the UI, and so do their waits:
        // also one that was due but not reached before the end.
        testTime = begin + 200ms;
        dispatcher.drain(0, 1s);
        dispatcher.close();
        dispatcher.drain(256, 1s);
        expect(!dispatcher.postAt(testTime, [] {}), "closed dispatcher accepted a delayed task");
        dispatcher.open();
        expect(executed.size() == 3, "a delayed task ran while the dispatcher was closed");
        testTime = begin + 1s;
        dispatcher.drain(256, 1s);
        expect(executed == std::vector<int>{1, 2, 3, 6, 5, 7, 4}, "delayed tasks did not survive a restart of the UI in order");
        expect(dispatcher.diagnostics().value().discarded == 0, "close counted surviving tasks as discarded");

        for (std::size_t i = 0; i < gui::UiDispatcher::kMaxPendingTasks; ++i) {
            expect(dispatcher.postAt(testTime, [] {}), "delayed queue filled early");
        }
        expect(!dispatcher.postAt(testTime, [] {}), "the number of delayed tasks is not limited");
        expect(dispatcher.post([] {}), "delayed tasks used up the queue");
        dispatcher.close();
    }

    void checkTimer() {
        gui::UiDispatcher dispatcher(testNow);
        dispatcher.open();
        const auto begin = testTime;
        const auto pass = [&](Clock::duration at) {
            testTime = begin + at;
            dispatcher.drain(256, 1s);
        };

        int fired = 0;
        gui::UiTimer timer([&] { ++fired; }, dispatcher);
        expect(timer.start(begin + 10ms), "timer rejected");
        expect(timer.start(begin + 30ms), "timer rejected");
        pass(20ms);
        expect(fired == 0, "a replaced time still fired");
        pass(100ms);
        pass(101ms);
        expect(fired == 1, "the timer did not fire exactly once");
        timer.start(begin + 110ms);
        timer.stop();
        pass(120ms);
        expect(fired == 1, "a stopped timer fired");

        // Stopped by a task ahead of it in the same pass.
        expect(dispatcher.post([&] { timer.stop(); }), "could not post");
        timer.start(begin + 130ms);
        pass(130ms);
        expect(fired == 1, "a timer fired after it was stopped in the same pass");

        // Repeats at its own pace: a long pause does not pile up runs.
        int runs = 0;
        std::unique_ptr<gui::UiTimer> repeating;
        repeating = std::make_unique<gui::UiTimer>([&] {
            if (++runs == 3) { repeating.reset(); return; } // may destroy itself
            repeating->start(testTime + 10ms);
        }, dispatcher);
        repeating->start(begin + 200ms);
        pass(500ms);
        pass(505ms);
        expect(runs == 1, "missed intervals were caught up");
        pass(510ms);
        pass(520ms);
        pass(530ms);
        expect(runs == 3 && !repeating, "a repeating timer did not stop from its callback");

        { gui::UiTimer gone([&] { ++fired; }, dispatcher); gone.start(begin + 540ms); }
        pass(550ms);
        expect(fired == 1, "a destroyed timer fired");

        timer.start(begin + 560ms);
        dispatcher.close();
        dispatcher.open();
        pass(570ms);
        expect(fired == 2, "a waiting timer did not survive a restart of the UI");
        dispatcher.close();
        expect(!timer.start(begin + 580ms), "a closed dispatcher accepted a timer");
    }

    // A timer that is started again, stopped or destroyed leaves nothing
    // behind that would fill the queue until its old time has come.
    void checkWithdrawnTimers() {
        const auto begin = testTime = Clock::time_point{};
        gui::UiDispatcher dispatcher([] { return testTime; });
        dispatcher.open();
        int fired = 0;
        gui::UiTimer timer([&] { ++fired; }, dispatcher), other([&] { ++fired; }, dispatcher);
        bool accepted = true;
        for (std::size_t i = 0; i < gui::UiDispatcher::kMaxPendingTasks; ++i) {
            accepted &= timer.start(begin + 1h);
            if (i % 2) { timer.stop(); }
            gui::UiTimer gone([] {}, dispatcher);
            accepted &= gone.start(begin + 1h);
        }
        accepted &= timer.start(begin + 1s) && other.start(begin + 1s);
        expect(accepted, "withdrawn timers fill the queue");
        testTime = begin + 1s;
        dispatcher.drain();
        expect(fired == 2, "the timers that were left did not fire once each");
        expect(dispatcher.untilNextDue(2h) == 2h, "a withdrawn timer still wakes the app loop");
        dispatcher.close();
    }
}

int main() {
    return test_support::run("ui_dispatcher_tests", [] {
        checkThreadAndOrdering();
        checkCapacityAndShutdown();
        checkTimeBudget();
        checkFailureLogLimit();
        checkWakeHandler();
        checkDelayedTasks();
        checkTimer();
        checkWithdrawnTimers();
    });
}
