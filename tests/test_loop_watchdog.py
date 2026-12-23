#!/usr/bin/env python3
"""src/loop_watchdog.cpp on a computer, with ESP-IDF's watchdog and the clock as a model.

Two tasks use the SD card: loop() and the App Store's installer. While one holds the
card, the other waits. A slow card must not restart the T-Deck, a deadlock must."""
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")

ARDUINO_H = """
#pragma once
#include <stdint.h>
typedef const char *TaskHandle_t;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m) crit(*(m), 1)
#define portEXIT_CRITICAL(m)  crit(*(m), -1)
void crit(int &mux, int step);
uint32_t millis();
void delay(uint32_t ms);
void vTaskDelay(uint32_t ticks);
TaskHandle_t xTaskGetCurrentTaskHandle();
"""
SYSTEM_H = """
#pragma once
typedef enum { ESP_RST_POWERON, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT } esp_reset_reason_t;
static inline esp_reset_reason_t esp_reset_reason() { return ESP_RST_POWERON; }
"""
WDT_H = """
#pragma once
#include <Arduino.h>
typedef int esp_err_t;
enum { ESP_OK, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG, ESP_ERR_NOT_FOUND };
esp_err_t esp_task_wdt_init(uint32_t seconds, bool panic);
esp_err_t esp_task_wdt_add(TaskHandle_t task);
esp_err_t esp_task_wdt_delete(TaskHandle_t task);
esp_err_t esp_task_wdt_reset();
"""

MODEL = r"""
#include <Arduino.h>
#include <esp_task_wdt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <vector>
#include "loop_watchdog.h"
#include "services/debug_trace.h"

static const char LOOP[] = "loop", INSTALLER[] = "installer", IDLE0[] = "idle";     /* cores 1, 0, 0 */

/* components/esp_system/task_wdt.c: the timer starts again once every task on the list
 * has reported. A task can only report for itself; one just added counts as reported. */
struct Entry { TaskHandle_t task; bool reported; };
static std::vector<Entry> list;
static uint32_t now_ms = 5000, t0, fed_ms, limit_ms;
static TaskHandle_t current = LOOP;
static int in_crit, no_memory;
static uint32_t slept;                      /* by the installer */

static void die(const char *what) { printf("%s %u\n", what, (unsigned)(now_ms - t0)); fflush(stdout); exit(0); }

static Entry *find(TaskHandle_t task, bool *others)
{
    Entry *mine = nullptr;
    *others = true;
    for(auto &e : list) {
        if(e.task == task) mine = &e;
        else if(!e.reported) *others = false;
    }
    return mine;
}
static void timer_again() { fed_ms = now_ms; for(auto &e : list) e.reported = false; }
static int report(TaskHandle_t task)
{
    bool others;
    Entry *e = find(task, &others);
    if(!e) return ESP_ERR_NOT_FOUND;
    e->reported = true;
    if(others) timer_again();
    return ESP_OK;
}
esp_err_t esp_task_wdt_init(uint32_t seconds, bool) { limit_ms = seconds * 1000; fed_ms = now_ms; return ESP_OK; }
esp_err_t esp_task_wdt_reset() { return report(current); }
esp_err_t esp_task_wdt_add(TaskHandle_t task)
{
    bool others;
    if(!task) task = current;
    if(find(task, &others)) return ESP_ERR_INVALID_ARG;
    if(no_memory) { no_memory--; return ESP_ERR_NO_MEM; }
    list.push_back({ task, true });
    if(others) timer_again();
    return ESP_OK;
}
esp_err_t esp_task_wdt_delete(TaskHandle_t task)
{
    bool others;
    if(!task) task = current;
    Entry *e = find(task, &others);
    if(!e) return ESP_ERR_INVALID_ARG;
    list.erase(list.begin() + (e - &list[0]));
    if(others) timer_again();
    return ESP_OK;
}

/* time passes; core 0's idle task gets a turn only when nothing else runs there */
static void pass(uint32_t ms, bool core0_free)
{
    while(ms--) {
        now_ms++;
        if(core0_free) report(IDLE0);
        if(limit_ms && now_ms - fed_ms >= limit_ms) die("restart");
    }
}
uint32_t millis() { return now_ms; }
void vTaskDelay(uint32_t ticks)
{
    if(in_crit) die("slept in a critical section");
    if(current == INSTALLER) slept += ticks;
    pass(ticks, true);
}
void delay(uint32_t ms) { vTaskDelay(ms); }
TaskHandle_t xTaskGetCurrentTaskHandle() { return current; }
void crit(int &mux, int step)
{
    if(step > 0 && mux) die("deadlock in a critical section");
    mux += step;
    in_crit += step;
}
extern "C" void lz_dbg_log(uint32_t, const char *, const char *, ...) {}

/* the installer uses the card for `ms`, one request after `step` ms, and nothing else
 * happens on core 0 */
static void installer(uint32_t ms, uint32_t step)
{
    current = INSTALLER;
    for(uint32_t end = now_ms + ms; now_ms < end; ) { lz_wdt_feed(); pass(step, false); }
    current = LOOP;
}
static void loop_runs(uint32_t ms)
{
    for(uint32_t end = now_ms + ms; now_ms < end; pass(20, true)) lz_wdt_at("test");
}
static bool watched() { bool o; return find(LOOP, &o) != nullptr; }

int main(int, char **argv)
{
    std::string what = argv[1];
    list.push_back({ IDLE0, true });         /* ESP-IDF starts with this one */
    lz_wdt_feed();                           /* setup() uses the card too: nothing to do yet */
    lz_wdt_start();
    loop_runs(1000);
    t0 = now_ms;

    if(what == "slow card") {                /* loop() waits 10 s, gets an error, and waits again */
        installer(10000, 300);
        installer(10000, 300);
        loop_runs(20000);
    } else if(what == "one long request") {  /* thousands of sectors in one go, never a pause */
        installer(40000, 2);
        loop_runs(20000);
        if(slept > 100) die("slept too much");
    } else if(what == "slow at every turn") {/* loop() gets the card for a moment each time */
        for(int i = 0; i < 20; i++) { installer(14000, 500); lz_wdt_feed(); }
        loop_runs(20000);
    } else if(what == "deadlock") {          /* both wait, for good */
        installer(5000, 300);
        pass(600000, true);
    } else if(what == "loop hangs") {        /* ...and the installer does not notice */
        installer(600000, 300);
    } else if(what == "alone") {
        pass(600000, true);
    } else if(what == "core 0 hangs") {      /* loop() runs, but something never lets core 0 rest */
        for(;;) { lz_wdt_at("test"); pass(20, false); }
    } else if(what == "paused") {            /* a console command that takes its time */
        lz_wdt_pause(true);
        lz_wdt_pause(true);
        installer(100000, 300);
        if(watched()) die("watched in a pause");
        lz_wdt_pause(false);
        installer(100000, 300);
        if(watched()) die("watched in a pause");
        lz_wdt_pause(false);
        if(!watched()) die("not watched after a pause");
        t0 = now_ms;
        pass(600000, true);
    } else if(what == "no memory") {         /* the list needs 12 bytes for each entry */
        no_memory = 1;
        installer(5000, 300);
        if(!watched()) die("no longer watched");
        no_memory = 1;
        lz_wdt_pause(true);
        lz_wdt_pause(false);
        loop_runs(100);
        t0 = now_ms;
        pass(600000, true);
    } else die("unknown case");
    die("alive");
}
"""


class TestLoopWatchdog(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = os.environ.get("CXX", "c++")
        if not shutil.which(cxx):
            raise unittest.SkipTest("no C++ compiler")
        cls.dir = tempfile.TemporaryDirectory()
        at = cls.dir.name
        for name, text in (("Arduino.h", ARDUINO_H), ("esp_attr.h", "#define RTC_NOINIT_ATTR\n"),
                           ("esp_system.h", SYSTEM_H), ("esp_task_wdt.h", WDT_H), ("model.cpp", MODEL)):
            with open(os.path.join(at, name), "w", encoding="utf-8") as f:
                f.write(text)
        cls.program = os.path.join(at, "model")
        subprocess.run([cxx, "-std=c++11", "-Wall", "-Wextra", "-DLZ_TARGET_TDECK",
                        "-I", at, "-I", os.path.join(ROOT, "src"), os.path.join(at, "model.cpp"),
                        os.path.join(ROOT, "src", "loop_watchdog.cpp"), "-o", cls.program], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.dir.cleanup()

    def play(self, case):
        out = subprocess.run([self.program, case], capture_output=True, text=True, timeout=60, check=True).stdout
        what, ms = out.strip().rsplit(" ", 1)
        return what, int(ms)

    def survives(self, case):
        self.assertEqual(self.play(case)[0], "alive", case)

    def restarts(self, case, lowest, highest):
        what, ms = self.play(case)
        self.assertEqual(what, "restart", case)
        self.assertTrue(lowest <= ms <= highest, f"{case}: restart after {ms} ms")

    def test_two_waits_for_a_slow_card(self):
        self.survives("slow card")

    def test_one_long_request(self):
        self.survives("one long request")

    def test_slow_card_at_every_turn(self):
        self.survives("slow at every turn")

    def test_deadlock_restarts(self):
        self.restarts("deadlock", 14900, 21000)

    def test_hang_restarts_although_the_installer_goes_on(self):
        self.restarts("loop hangs", 14900, 76000)

    def test_hang_restarts(self):
        self.restarts("alone", 14900, 15100)
        self.restarts("core 0 hangs", 14900, 15100)

    def test_paused(self):
        self.restarts("paused", 14900, 15100)

    def test_no_memory_for_the_list(self):
        self.restarts("no memory", 14900, 15100)


if __name__ == "__main__":
    unittest.main()
