#include "install_screen.h"
#include "disc_installer.h"
#include "runtime/gl_api.h"
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <functional>
#include <string>
#include <vector>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>

namespace fs = std::filesystem;

namespace nwii::install {

namespace {

// 5x7 glyphs, one byte per row, bit 4 = leftmost column.
struct Glyph { char c; uint8_t rows[7]; };
constexpr Glyph kFont[] = {
    {'A', {14, 17, 17, 31, 17, 17, 17}}, {'B', {30, 17, 17, 30, 17, 17, 30}},
    {'C', {14, 17, 16, 16, 16, 17, 14}}, {'D', {30, 17, 17, 17, 17, 17, 30}},
    {'E', {31, 16, 16, 30, 16, 16, 31}}, {'F', {31, 16, 16, 30, 16, 16, 16}},
    {'G', {14, 17, 16, 23, 17, 17, 15}}, {'H', {17, 17, 17, 31, 17, 17, 17}},
    {'I', {14, 4, 4, 4, 4, 4, 14}},      {'J', {7, 2, 2, 2, 2, 18, 12}},
    {'K', {17, 18, 20, 24, 20, 18, 17}}, {'L', {16, 16, 16, 16, 16, 16, 31}},
    {'M', {17, 27, 21, 21, 17, 17, 17}}, {'N', {17, 17, 25, 21, 19, 17, 17}},
    {'O', {14, 17, 17, 17, 17, 17, 14}}, {'P', {30, 17, 17, 30, 16, 16, 16}},
    {'Q', {14, 17, 17, 17, 21, 18, 13}}, {'R', {30, 17, 17, 30, 20, 18, 17}},
    {'S', {15, 16, 16, 14, 1, 1, 30}},   {'T', {31, 4, 4, 4, 4, 4, 4}},
    {'U', {17, 17, 17, 17, 17, 17, 14}}, {'V', {17, 17, 17, 17, 17, 10, 4}},
    {'W', {17, 17, 17, 21, 21, 21, 10}}, {'X', {17, 17, 10, 4, 10, 17, 17}},
    {'Y', {17, 17, 10, 4, 4, 4, 4}},     {'Z', {31, 1, 2, 4, 8, 16, 31}},
    {'0', {14, 17, 19, 21, 25, 17, 14}}, {'1', {4, 12, 4, 4, 4, 4, 14}},
    {'2', {14, 17, 1, 2, 4, 8, 31}},     {'3', {31, 2, 4, 2, 1, 17, 14}},
    {'4', {2, 6, 10, 18, 31, 2, 2}},     {'5', {31, 16, 30, 1, 1, 17, 14}},
    {'6', {6, 8, 16, 30, 17, 17, 14}},   {'7', {31, 1, 2, 4, 8, 8, 8}},
    {'8', {14, 17, 17, 14, 17, 17, 14}}, {'9', {14, 17, 17, 15, 1, 2, 12}},
    {'.', {0, 0, 0, 0, 0, 12, 12}},      {'/', {0, 1, 2, 4, 8, 16, 0}},
    {'%', {24, 25, 2, 4, 8, 19, 3}},     {':', {0, 12, 12, 0, 12, 12, 0}},
    {'-', {0, 0, 0, 31, 0, 0, 0}},       {'_', {0, 0, 0, 0, 0, 0, 31}},
    {',', {0, 0, 0, 0, 12, 4, 8}},       {'(', {2, 4, 8, 8, 8, 4, 2}},
    {')', {8, 4, 2, 2, 2, 4, 8}},
};

const Glyph* find_glyph(char c) {
    c = char(std::toupper(static_cast<unsigned char>(c)));
    for (const auto& g : kFont)
        if (g.c == c) return &g;
    return nullptr;
}

struct Screen {
    int width = 0, height = 0;

    void rect(int x, int y, int w, int h, float r, float g, float b) {
        if (w <= 0 || h <= 0) return;
        glScissor(x, height - y - h, w, h);
        glClearColor(r, g, b, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }

    // Text in uppercase block letters; runs of lit pixels become one rect.
    void text(int x, int y, int scale, const std::string& s, float r = 1, float g = 1, float b = 1) {
        for (size_t i = 0; i < s.size(); ++i) {
            const Glyph* glyph = find_glyph(s[i]);
            if (!glyph) continue;
            const int gx = x + int(i) * 6 * scale;
            for (int row = 0; row < 7; ++row) {
                for (int col = 0; col < 5;) {
                    if (!(glyph->rows[row] & (16 >> col))) { ++col; continue; }
                    int run = col;
                    while (run < 5 && (glyph->rows[row] & (16 >> run))) ++run;
                    rect(gx + col * scale, y + row * scale, (run - col) * scale, scale, r, g, b);
                    col = run;
                }
            }
        }
    }

    void centered(int y, int scale, const std::string& s, float r = 1, float g = 1, float b = 1) {
        text((width - int(s.size()) * 6 * scale) / 2, y, scale, s, r, g, b);
    }
};

std::string upper(std::string s) {
    for (auto& c : s) c = char(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

fs::path find_image(const fs::path& dir) {
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::string ext = it->path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext == ".rvz" && it->is_regular_file(ec)) return it->path();
    }
    return {};
}

// Draws one frame; returns false when the user closes the app.
bool frame(SDL_Window* window, const std::function<void(Screen&)>& draw) {
    SDL_Event e;
    while (SDL_PollEvent(&e))
        if (e.type == SDL_QUIT) return false;
    Screen screen;
    SDL_GL_GetDrawableSize(window, &screen.width, &screen.height);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, screen.width, screen.height);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0.05f, 0.06f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    draw(screen);
    glDisable(GL_SCISSOR_TEST);
    SDL_GL_SwapWindow(window);
    return true;
}

// Shows a message until the user closes the app.
void wait_with_message(SDL_Window* window, const std::vector<std::string>& lines, bool error) {
    while (frame(window, [&](Screen& s) {
        const int scale = std::max(2, s.height / 160);
        int y = s.height / 4;
        s.centered(y, scale + 1, error ? "ERROR" : "MARIO KART WII", error ? 1.0f : 0.4f,
                   error ? 0.3f : 0.8f, error ? 0.3f : 1.0f);
        y += 14 * (scale + 1);
        for (const auto& line : lines) {
            s.centered(y, scale, upper(line));
            y += 11 * scale;
        }
    }))
        SDL_Delay(100);
}

}

bool run_install_screen(SDL_Window* window, const fs::path& sources, const fs::path& target) {
    std::error_code ec;
    fs::create_directories(sources, ec);
    const fs::path image = find_image(sources);
    if (image.empty()) {
        wait_with_message(window,
                          {"Copia el archivo .rvz del juego en:",
                           "Android/data/org.nwiirecomp.mkwii/files/sources",
                           "y vuelve a abrir la app."},
                          false);
        return false;
    }

    std::mutex mutex;
    InstallProgress progress;
    std::atomic<bool> finished{false}, ok{false}, cancel{false};
    std::string error;
    std::thread worker([&] {
        std::string err;
        const bool result = install_rvz(image.string(), target.string(),
            [&](const InstallProgress& p) {
                std::lock_guard<std::mutex> lock(mutex);
                progress = p;
                return !cancel.load();
            },
            err);
        {
            std::lock_guard<std::mutex> lock(mutex);
            error = err;
        }
        ok = result;
        finished = true;
    });

    std::cout << "[Install] " << image << " -> " << target << std::endl;
    bool open = true;
    while (!finished) {
        InstallProgress p;
        {
            std::lock_guard<std::mutex> lock(mutex);
            p = progress;
        }
        open = frame(window, [&](Screen& s) {
            const int scale = std::max(2, s.height / 160);
            const float fraction = p.total_bytes ? float(double(p.done_bytes) / double(p.total_bytes)) : 0.0f;
            int y = s.height / 4;
            s.centered(y, scale + 1, "INSTALANDO MARIO KART WII", 0.4f, 0.8f, 1.0f);
            y += 16 * (scale + 1);
            const int bar_w = s.width * 3 / 4, bar_h = 8 * scale, bar_x = (s.width - bar_w) / 2;
            s.rect(bar_x, y, bar_w, bar_h, 0.2f, 0.22f, 0.3f);
            s.rect(bar_x, y, int(bar_w * fraction), bar_h, 0.3f, 0.75f, 0.35f);
            y += bar_h + 6 * scale;
            s.centered(y, scale, std::to_string(int(fraction * 100)) + "%  ARCHIVO " +
                                     std::to_string(p.done_files) + "/" +
                                     std::to_string(p.total_files));
            y += 11 * scale;
            std::string current = p.current;
            if (current.size() > 48) current = "..." + current.substr(current.size() - 45);
            s.centered(y, scale, current, 0.7f, 0.7f, 0.7f);
            y += 16 * scale;
            s.centered(y, scale, "NO CIERRES LA APP", 1.0f, 0.85f, 0.3f);
        });
        if (!open) {
            cancel = true;
            break;
        }
        SDL_Delay(100);
    }
    worker.join();
    if (!open) return false;
    if (!ok) {
        std::cout << "[Install] failed: " << error << std::endl;
        wait_with_message(window, {"No se pudo instalar:", error,
                                   "El archivo .rvz no se borro."},
                          true);
        return false;
    }
    // Installed and complete: the source image is no longer needed.
    fs::remove(image, ec);
    std::cout << "[Install] done, removed " << image << (ec ? " (failed)" : "") << std::endl;
    const auto shown = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - shown < std::chrono::seconds(2) &&
           frame(window, [&](Screen& s) {
               s.centered(s.height / 2, std::max(3, s.height / 120), "INSTALACION COMPLETA", 0.3f, 0.9f, 0.4f);
           }))
        SDL_Delay(50);
    return true;
}

}
