// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: last words for process ends the runner's CPU fault handler cannot see. An uncaught
// C++ exception (std::terminate) or abort() never raises a CPU exception, so libnx's exception
// hook (crash_report.c) records nothing for them. Both log what they can and sync the SD log.
#include <cstdio>
#include <cstdlib>
#include <cxxabi.h>
#include <exception>
#include <string>
#include <typeinfo>
#include <unistd.h>

static void sync_log() {
    std::fflush(stderr);
    (void)fsync(2);
}

extern "C" void bbgpu_switch_install_crash_hooks(void) {
    std::set_terminate([] {
        std::string type = "no active exception", what;
        if (const std::exception_ptr current = std::current_exception()) {
            try {
                std::rethrow_exception(current);
            } catch (const std::exception& e) {
                int status = 0;
                char* name = abi::__cxa_demangle(typeid(e).name(), nullptr, nullptr, &status);
                type = status == 0 && name ? name : typeid(e).name();
                std::free(name);
                what = e.what();
            } catch (...) {
                type = "non-std exception";
            }
        }
        std::fprintf(stderr, "bbgpu FATAL: std::terminate: %s: %s\n", type.c_str(), what.c_str());
        sync_log();
        std::_Exit(70);
    });
}
