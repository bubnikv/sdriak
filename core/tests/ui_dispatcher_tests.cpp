#include "test_support.h"

#include <gui/ui_dispatcher.h>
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
}

int main() {
    return test_support::run("ui_dispatcher_tests", [] {
        checkThreadAndOrdering();
        checkCapacityAndShutdown();
        checkTimeBudget();
        checkFailureLogLimit();
        checkWakeHandler();
    });
}
