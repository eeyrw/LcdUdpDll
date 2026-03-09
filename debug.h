#ifndef DEBUG_H
#define DEBUG_H

#include <windows.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

/*
 * Debug output via OutputDebugString.
 *
 * Define DEBUG_LEVEL_1_EN for basic diagnostics (init, shutdown, state changes).
 * Define DEBUG_LEVEL_2_EN for verbose tracing (every heartbeat, every frame send).
 *
 * View output with DebugView (Sysinternals) or Visual Studio Output window.
 */

#if defined(DEBUG_LEVEL_1_EN) || defined(DEBUG_LEVEL_2_EN)

void WINAPI DebugString(LPCSTR format, ...);

/* Level 1: important events (init, shutdown, connect/disconnect, errors) */
#ifdef DEBUG_LEVEL_1_EN
#define d1printf(fmt, ...) DebugString("[LCD_UDP] " fmt, ##__VA_ARGS__)
#else
#define d1printf(fmt, ...) ((void)0)
#endif

/* Level 2: verbose (heartbeat send/recv, frame send, dirty flags) */
#ifdef DEBUG_LEVEL_2_EN
#define d2printf(fmt, ...) DebugString("[LCD_UDP] " fmt, ##__VA_ARGS__)
#else
#define d2printf(fmt, ...) ((void)0)
#endif

#else

#define d1printf(fmt, ...) ((void)0)
#define d2printf(fmt, ...) ((void)0)

#endif /* DEBUG_LEVEL_*_EN */

#endif /* DEBUG_H */
