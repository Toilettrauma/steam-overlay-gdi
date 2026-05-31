// GDI texture cache + back-buffer для software-рендера overlay'я.
//
// Steam грузит текстуры (LoadTexture) и рисует их sub-rect'ами в
// DrawTexturedRect. Мы держим каждую текстуру как DIB section, каждый
// DrawRect blend'им в общий back-buffer software'но (с color modulation),
// и в конце кадра одной BitBlt презентуем в окно.
//
// Атлас может приходить кусками (partial updates). Реальная dim атласа
// Steam не передаёт явно — autosize: расширяем DIB до (update_x+w,
// update_y+h) если нужно.

#pragma once

#include <cstdint>
#include <Windows.h>

// Главный цикл клирит back-buffer каждый кадр, а презентует только если
// в этом кадре что-то нарисовали. Steam не всегда шлёт DrawRect'ы в
// каждом нашем тике (FPS counter обновляется ~30Hz, мы работаем на 60Hz)
// — без этого флага окно мигало бы.
extern bool g_drew_this_frame;

void Tex_LoadOrUpdate(uint32_t id, uint32_t ux, uint32_t uy,
                      uint32_t w, uint32_t h, const void* src);
void Tex_Delete(uint32_t id);

void Tex_ClearBackBuffer(uint32_t argb);
void Tex_PresentToWindow();

// Сохранить текущее содержимое back-buffer'а в BMP. Используется как
// screenshot capture path (вызывается из vtable slot 14 при F12).
void Tex_SaveBackBufferToBMP(const char* filename);

// Пересоздать back-buffer под новый размер client area. Вызывается из
// WM_SIZE WndProc'а. Без этого resize окна оставит DIB в старом размере —
// Steam рендерит в свою область (0..oldW, 0..oldH), BitBlt в окно копирует
// тот же кусок → overlay прижат к левому-верхнему углу при увеличении.
void Tex_OnWindowResize();
void Tex_DrawRect(uint32_t textureID,
                  int dx, int dy, int dw, int dh,
                  float u0, float v0, float u1, float v1,
                  uint32_t color);

// Доступ к back-buffer'у нужен WndProc'у для WM_PAINT'а.
extern HDC g_back_dc;
extern int g_back_w;
extern int g_back_h;
