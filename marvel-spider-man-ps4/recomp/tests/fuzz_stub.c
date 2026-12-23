/* The runner's functions bbcpu calls, for the fuzzer. */
#include <stdint.h>
void bbcpu_fatal_leave(void) {}
void bbcpu_write_watch_hit(uint64_t address, uint64_t size) { (void)address; (void)size; }
