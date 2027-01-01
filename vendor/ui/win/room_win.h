#pragma once
#include <windows.h>
#include <stdbool.h>
#include <stddef.h>

// Blood Widow: room whose memory can be given back and taken again; the address stays, the contents don't.
static inline void *ui_room(size_t bytes) { return VirtualAlloc(NULL, bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE); }
static inline void ui_room_free(void *p) { if (p) (void)VirtualFree(p, 0u, MEM_RELEASE); }
static inline void ui_room_rest(void *p, size_t bytes) { if (p) (void)VirtualFree(p, bytes, MEM_DECOMMIT); }
static inline bool ui_room_wake(void *p, size_t bytes) { return !p || VirtualAlloc(p, bytes, MEM_COMMIT, PAGE_READWRITE) != NULL; }
