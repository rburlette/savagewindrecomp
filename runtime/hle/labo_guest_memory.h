// Small Windows-only diagnostic copy guard (implemented once in runtime/hle/labo_guest_memory.c).
// Never touches reserved/unmapped guest pages; shares one TLS page cache across all PC VR hooks on a thread.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

bool labo_guest_copy(uint64_t address, void *buffer, size_t bytes, bool write);
