// IPC stream writers — наша сторона общения с gameoverlayui64.exe.
//
// Архитектура: Steam использует именованные shared memory регионы (named
// FileMapping'и + Event'ы) как ring buffer'ы. Writer пишет, signal'ит
// "_written" event, reader читает.
//
// PIDStream — singleton-канал куда мы регистрируем себя как «игра требует
// overlay». Запись type=1 триггерит spawn gameoverlayui64.exe для нашего PID.
// InputStream — наши команды (open/close overlay, mouse, kbd) для gameoverlayui.

#pragma once

#include <cstdint>
#include <Windows.h>

// Запись type=1 в GameOverlayRender_PIDStream → Steam спавнит
// gameoverlayui64.exe для нашего PID. Должен подцепить наши shared mem'ы.
bool WritePIDStreamSpawnRecord(uint32_t appid, HWND hwnd);

// InputStream opcode 0 = enable overlay, opcode 1 = disable.
// Подтверждено логами gameoverlayui:
//   opcode 0 → "Overlay enable requested by game"
//   opcode 1 → "Overlay disable requested by game"
bool SendOverlayActivate(uint32_t op_open_or_close);
