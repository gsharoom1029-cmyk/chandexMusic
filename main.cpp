// Чандекс Музыка — C++ / raylib, Android
#include "raylib.h"
#include <android_native_app_glue.h>
#include <jni.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

extern "C" struct android_app *GetAndroidApp(void);
using std::string;

struct Track { string id, title, artist; int duration = 0; };

// ---------- Java через JNI ----------
struct Env {
    JavaVM *vm; JNIEnv *e = nullptr;
    Env() : vm(GetAndroidApp()->activity->vm) { vm->AttachCurrentThread(&e, nullptr); }
    ~Env() { vm->DetachCurrentThread(); }
};
static bool failed(JNIEnv *e) {
    if (!e->ExceptionCheck()) return false;
    e->ExceptionClear(); return true;
}
static jmethodID method(JNIEnv *e, jobject o, const char *n, const char *s) {
    jclass c = e->GetObjectClass(o);
    jmethodID m = e->GetMethodID(c, n, s);
    e->DeleteLocalRef(c); return m;
}
static string httpGet(JNIEnv *e, const string &url) {
    string out;
    jclass uc = e->FindClass("java/net/URL");
    jobject u = e->NewObject(uc, e->GetMethodID(uc, "<init>", "(Ljava/lang/String;)V"), e->NewStringUTF(url.c_str()));
    if (failed(e)) return out;
    jobject con = e->CallObjectMethod(u, method(e, u, "openConnection", "()Ljava/net/URLConnection;"));
    if (failed(e)) return out;
    e->CallVoidMethod(con, method(e, con, "setConnectTimeout", "(I)V"), 10000);
    e->CallVoidMethod(con, method(e, con, "setReadTimeout", "(I)V"), 15000);
    jobject in = e->CallObjectMethod(con, method(e, con, "getInputStream", "()Ljava/io/InputStream;"));
    if (failed(e)) return out;
    jmethodID read = method(e, in, "read", "([B)I");
    jbyteArray buf = e->NewByteArray(8192);
    while (true) {
        jint n = e->CallIntMethod(in, read, buf);
        if (failed(e)) { out.clear(); break; }
        if (n <= 0) break;
        size_t old = out.size(); out.resize(old + n);
        e->GetByteArrayRegion(buf, 0, n, (jbyte *)&out[old]);
    }
    e->CallVoidMethod(in, method(e, in, "close", "()V")); failed(e);
    return out;
}

// ---------- маленький разбор JSON ----------
struct Json {
    const string &s; size_t p = 0;
    void ws() { while (p < s.size() && (unsigned char)s[p] <= ' ') p++; }
    bool eat(char c) { ws(); if (p < s.size() && s[p] == c) { p++; return true; } return false; }
    static void utf8(string &o, unsigned c) {
        if (c < 0x80) o += (char)c;
        else if (c < 0x800) { o += (char)(0xC0 | c >> 6); o += (char)(0x80 | (c & 63)); }
        else { o += (char)(0xE0 | c >> 12); o += (char)(0x80 | ((c >> 6) & 63)); o += (char)(0x80 | (c & 63)); }
    }
    string str() {
        string o; if (!eat('"')) return o;
        while (p < s.size() && s[p] != '"') {
            char c = s[p++];
            if (c != '\\' || p >= s.size()) { o += c; continue; }
            c = s[p++];
            if (c == 'u' && p + 4 <= s.size()) {
                unsigned v = strtoul(s.substr(p, 4).c_str(), nullptr, 16); p += 4;
                if (v < 0xD800 || v > 0xDFFF) utf8(o, v);
            } else o += (c == 'n' || c == 't' || c == 'r') ? ' ' : c;
        }
        p++; return o;
    }
    void skip() {
        ws(); if (p >= s.size()) return;
        if (s[p] == '"') { str(); return; }
        if (eat('{')) { while (p < s.size() && !eat('}')) { str(); eat(':'); skip(); eat(','); } return; }
        if (eat('[')) { while (p < s.size() && !eat(']')) { skip(); eat(','); } return; }
        while (p < s.size() && s[p] != ',' && s[p] != '}' && s[p] != ']') p++;
    }
    // вызывает f(key) для каждого поля объекта
    template <class F> void object(F f) {
        if (!eat('{')) { skip(); return; }
        while (p < s.size() && !eat('}')) { string k = str(); eat(':'); ws(); f(k); eat(','); }
    }
};
static std::vector<Track> parseTracks(const string &body) {
    std::vector<Track> r; Json j{body};
    j.object([&](const string &k) {
        if (k != "data" || !j.eat('[')) { j.skip(); return; }
        while (j.p < body.size() && !j.eat(']')) {
            Track t;
            j.object([&](const string &f) {
                if (f == "id") t.id = j.str();
                else if (f == "title") t.title = j.str();
                else if (f == "duration") { t.duration = atoi(body.c_str() + j.p); j.skip(); }
                else if (f == "user") j.object([&](const string &u) { if (u == "name") t.artist = j.str(); else j.skip(); });
                else j.skip();
            });
            if (!t.id.empty()) r.push_back(t);
            j.eat(',');
        }
    });
    return r;
}

// ---------- поиск ----------
static const string API = "https://api.audius.co/v1/tracks/";
static std::mutex mtx;
static std::vector<Track> results, favs, queueList;
static std::atomic<bool> searching{false};
static string status = "Напиши название песни";

static string urlEncode(const string &s) {
    string o; const char *h = "0123456789ABCDEF";
    for (unsigned char c : s) {
        if (isalnum(c)) o += c; else { o += '%'; o += h[c >> 4]; o += h[c & 15]; }
    }
    return o;
}
static void search(string q) {
    if (q.empty() || searching.exchange(true)) return;
    { std::lock_guard<std::mutex> l(mtx); status = "Ищу..."; results.clear(); }
    std::thread([q] {
        Env env;
        string body = httpGet(env.e, API + "search?app_name=ChandexMusic&query=" + urlEncode(q));
        auto found = parseTracks(body);
        std::lock_guard<std::mutex> l(mtx);
        results = found;
        status = body.empty() ? "Ошибка сети" : found.empty() ? "Ничего не найдено" : "";
        searching = false;
    }).detach();
}

// ---------- плеер (android.media.MediaPlayer) ----------
static std::atomic<int> wantIndex{-1}, seekTo{-1};
static std::atomic<bool> paused{false}, repeatOne{false}, running{true};
static std::atomic<int> posMs{0}, durMs{0}, curIndex{-1};
static std::atomic<bool> loading{false};

static void playerThread() {
    Env env; JNIEnv *e = env.e;
    jclass mc = e->FindClass("android/media/MediaPlayer");
    jobject mp = e->NewObject(mc, e->GetMethodID(mc, "<init>", "()V"));
    auto id = [&](const char *n, const char *s) { return e->GetMethodID(mc, n, s); };
    jmethodID reset = id("reset", "()V"), src = id("setDataSource", "(Ljava/lang/String;)V"),
        prepare = id("prepare", "()V"), start = id("start", "()V"), pause = id("pause", "()V"),
        isPlaying = id("isPlaying", "()Z"), position = id("getCurrentPosition", "()I"),
        duration = id("getDuration", "()I"), seek = id("seekTo", "(I)V"), release = id("release", "()V");
    bool ready = false; int errors = 0;
    while (running) {
        int want = wantIndex.exchange(-1);
        if (want >= 0) {
            string tid;
            { std::lock_guard<std::mutex> l(mtx); if (want < (int)queueList.size()) tid = queueList[want].id; }
            if (tid.empty()) continue;
            curIndex = want; ready = false; loading = true; paused = false; posMs = 0; durMs = 0;
            e->CallVoidMethod(mp, reset); failed(e);
            jstring u = e->NewStringUTF((API + tid + "/stream?app_name=ChandexMusic").c_str());
            e->CallVoidMethod(mp, src, u);
            bool bad = failed(e);
            if (!bad) { e->CallVoidMethod(mp, prepare); bad = failed(e); }
            e->DeleteLocalRef(u);
            loading = false;
            if (!bad) { e->CallVoidMethod(mp, start); ready = !failed(e); errors = 0; durMs = e->CallIntMethod(mp, duration); }
            else if (++errors < 3) {   // трек недоступен — пробуем следующий
                std::lock_guard<std::mutex> l(mtx);
                if (!queueList.empty()) wantIndex = (want + 1) % (int)queueList.size();
            }
        }
        if (ready) {
            int s = seekTo.exchange(-1);
            if (s >= 0) e->CallVoidMethod(mp, seek, s);
            bool playing = e->CallBooleanMethod(mp, isPlaying);
            if (paused && playing) e->CallVoidMethod(mp, pause);
            posMs = e->CallIntMethod(mp, position);
            if (!paused && !playing) {
                if (durMs > 0 && posMs > durMs - 1500) {   // песня закончилась
                    std::lock_guard<std::mutex> l(mtx);
                    int n = queueList.size();
                    if (n) wantIndex = repeatOne ? curIndex.load() : (curIndex + 1) % n;
                    ready = false;
                } else e->CallVoidMethod(mp, start);
            }
            failed(e);
        }
        WaitTime(0.1);
    }
    e->CallVoidMethod(mp, release); failed(e);
}

// ---------- избранное ----------
static string favPath() { return string(GetAndroidApp()->activity->internalDataPath) + "/favorites.txt"; }
static void loadFavs() {
    std::ifstream f(favPath()); Track t; string d;
    while (std::getline(f, t.id) && std::getline(f, t.title) && std::getline(f, t.artist) && std::getline(f, d)) {
        t.duration = atoi(d.c_str()); favs.push_back(t);
    }
}
static void saveFavs() {
    std::ofstream f(favPath());
    for (auto &t : favs) f << t.id << '\n' << t.title << '\n' << t.artist << '\n' << t.duration << '\n';
}
static int favIndex(const string &id) {
    for (size_t i = 0; i < favs.size(); i++) if (favs[i].id == id) return i;
    return -1;
}

// ---------- интерфейс ----------
static Font font; static float u = 1; static bool tap = false;
static const Color BG = {18,18,20,255}, CARD = {34,34,38,255}, ACC = {255,204,0,255};

static void loadFont() {
    std::ifstream f("/system/fonts/Roboto-Regular.ttf", std::ios::binary);
    string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<int> cp;
    for (int c = 32; c < 127; c++) cp.push_back(c);
    for (int c = 0x400; c < 0x460; c++) cp.push_back(c);
    font = data.empty() ? GetFontDefault()
        : LoadFontFromMemory(".ttf", (const unsigned char *)data.data(), data.size(), (int)(20 * u), cp.data(), cp.size());
}
static void text(const string &s, float x, float y, float size, Color c) {
    DrawTextEx(font, s.c_str(), {x, y}, size * u, 0, c);
}
static bool hit(Rectangle r) { return tap && CheckCollisionPointRec(GetMousePosition(), r); }
static bool button(Rectangle r, const string &label, bool on = false) {
    DrawRectangleRounded(r, 0.3f, 6, on ? ACC : CARD);
    Vector2 m = MeasureTextEx(font, label.c_str(), 16 * u, 0);
    text(label, r.x + (r.width - m.x) / 2, r.y + (r.height - m.y) / 2, 16, on ? BG : WHITE);
    return hit(r);
}
static void star(float x, float y, bool on) {
    DrawPoly({x, y}, 5, 11 * u, -90, on ? ACC : GRAY);
    if (!on) DrawPoly({x, y}, 5, 7 * u, -90, BG);
}
static string mmss(int sec) { return TextFormat("%d:%02d", sec / 60, sec % 60); }

int main() {
    InitWindow(0, 0, "Chandex Music");
    SetTargetFPS(60); SetExitKey(0);
    u = GetScreenWidth() / 360.0f;
    loadFont(); loadFavs();
    std::thread player(playerThread);

    const std::vector<string> RU = {"йцукенгшщзх", "фывапролджэ", "ячсмитьбюъё"};
    const std::vector<string> EN = {"qwertyuiop", "asdfghjkl", "zxcvbnm"};
    string query; bool kb = false, ru = true; int tab = 0;
    float scroll = 0, startY = 0, lastY = 0; bool dragged = false;

    while (!WindowShouldClose()) {
        float W = GetScreenWidth(), H = GetScreenHeight();
        Vector2 m = GetMousePosition();
        tap = false;
        if (IsMouseButtonPressed(0)) { startY = lastY = m.y; dragged = false; }
        float listTop = 108 * u, playerH = 130 * u, kbH = kb ? 200 * u : 0;
        float listBottom = H - (kb ? kbH : playerH);
        if (IsMouseButtonDown(0)) {
            if (fabsf(m.y - startY) > 10 * u) dragged = true;
            if (dragged && startY > listTop && startY < listBottom) scroll += lastY - m.y;
            lastY = m.y;
        }
        if (IsMouseButtonReleased(0) && !dragged) tap = true;
        if (IsKeyPressed(KEY_BACK)) kb = false;

        BeginDrawing(); ClearBackground(BG);
        std::vector<Track> list; string st;
        {
            std::lock_guard<std::mutex> l(mtx);
            list = tab == 0 ? results : favs; st = status;
        }
        if (tab == 1) st = favs.empty() ? "В избранном пусто" : "";

        // список песен
        float rowH = 60 * u;
        scroll = std::max(0.0f, std::min(scroll, list.size() * rowH - (listBottom - listTop)));
        BeginScissorMode(0, listTop, W, listBottom - listTop);
        if (!st.empty()) text(st, 16 * u, listTop + 20 * u, 17, GRAY);
        for (size_t i = 0; i < list.size(); i++) {
            float y = listTop + i * rowH - scroll;
            if (y + rowH < listTop || y > listBottom) continue;
            Track &t = list[i];
            BeginScissorMode(0, listTop, W - 100 * u, listBottom - listTop);
            text(t.title, 16 * u, y + 9 * u, 17, WHITE);
            text(t.artist, 16 * u, y + 33 * u, 14, GRAY);
            EndScissorMode();
            BeginScissorMode(0, listTop, W, listBottom - listTop);
            text(mmss(t.duration), W - 92 * u, y + 22 * u, 14, GRAY);
            star(W - 30 * u, y + 30 * u, favIndex(t.id) >= 0);
            if (m.y > listTop && m.y < listBottom) {
                if (hit({W - 55 * u, y, 55 * u, rowH})) {
                    int f = favIndex(t.id);
                    if (f >= 0) favs.erase(favs.begin() + f); else favs.push_back(t);
                    saveFavs();
                } else if (hit({0, y, W - 55 * u, rowH})) {
                    std::lock_guard<std::mutex> l(mtx);
                    queueList = list; wantIndex = i; kb = false; tap = false;
                }
            }
        }
        EndScissorMode();

        // шапка
        text("Чандекс Музыка", 16 * u, 10 * u, 22, ACC);
        Rectangle box = {12 * u, 40 * u, W - 92 * u, 32 * u};
        DrawRectangleRounded(box, 0.4f, 6, CARD);
        text(query.empty() ? "Название песни..." : query + (kb ? "|" : ""), box.x + 10 * u, box.y + 7 * u, 17, query.empty() ? GRAY : WHITE);
        if (hit(box)) { kb = true; tab = 0; }
        if (button({W - 74 * u, 40 * u, 62 * u, 32 * u}, "Поиск", true)) { search(query); kb = false; tab = 0; scroll = 0; }
        if (button({12 * u, 76 * u, W / 2 - 16 * u, 28 * u}, "Результаты", tab == 0)) { tab = 0; scroll = 0; }
        if (button({W / 2 + 4 * u, 76 * u, W / 2 - 16 * u, 28 * u}, "Избранное", tab == 1)) { tab = 1; scroll = 0; kb = false; }

        if (kb) {   // своя клавиатура
            float top = H - kbH;
            DrawRectangle(0, top, W, kbH, BG);
            const auto &rows = ru ? RU : EN;
            for (int r = 0; r < 3; r++) {
                int count = 0; const char *p = rows[r].c_str(); int step = ru ? 2 : 1;
                count = rows[r].size() / step;
                float kw = W / (ru ? 11 : 10), x = (W - count * kw) / 2;
                for (int k = 0; k < count; k++) {
                    string ch(p + k * step, step);
                    if (button({x + k * kw + u, top + r * 48 * u + 4 * u, kw - 2 * u, 44 * u}, ch)) query += ch;
                }
            }
            float y = top + 150 * u;
            if (button({4 * u, y, 70 * u, 44 * u}, ru ? "EN" : "RU")) ru = !ru;
            if (button({80 * u, y, W - 230 * u, 44 * u}, "пробел")) query += ' ';
            if (button({W - 144 * u, y, 60 * u, 44 * u}, "стереть") && !query.empty()) {
                while (!query.empty() && (query.back() & 0xC0) == 0x80) query.pop_back();
                if (!query.empty()) query.pop_back();
            }
            if (button({W - 78 * u, y, 74 * u, 44 * u}, "Найти", true)) { search(query); kb = false; scroll = 0; }
        } else {    // плеер
            float top = H - playerH;
            DrawRectangle(0, top, W, playerH, CARD);
            string now = "Ничего не играет"; int n = 0;
            {
                std::lock_guard<std::mutex> l(mtx);
                n = queueList.size();
                if (curIndex >= 0 && curIndex < n) now = queueList[curIndex].artist + " — " + queueList[curIndex].title;
            }
            if (loading) now = "Загрузка...";
            BeginScissorMode(12 * u, top, W - 24 * u, 30 * u);
            text(now, 14 * u, top + 8 * u, 16, WHITE);
            EndScissorMode();
            float bx = 50 * u, bw = W - 100 * u, by = top + 44 * u;
            float k = durMs > 0 ? (float)posMs / durMs : 0;
            DrawRectangle(bx, by, bw, 4 * u, DARKGRAY);
            DrawRectangle(bx, by, bw * k, 4 * u, ACC);
            text(mmss(posMs / 1000), 10 * u, by - 6 * u, 13, GRAY);
            text(mmss(durMs / 1000), W - 40 * u, by - 6 * u, 13, GRAY);
            if (durMs > 0 && hit({bx, by - 14 * u, bw, 32 * u})) seekTo = (int)((m.x - bx) / bw * durMs);
            float y = top + 68 * u, w = (W - 40 * u) / 4;
            if (button({8 * u, y, w, 46 * u}, "|<<") && n) wantIndex = (curIndex - 1 + n) % n;
            if (button({16 * u + w, y, w, 46 * u}, paused ? "Играть" : "Пауза", true) && n) paused = !paused;
            if (button({24 * u + 2 * w, y, w, 46 * u}, ">>|") && n) wantIndex = (curIndex + 1) % n;
            if (button({32 * u + 3 * w, y, w, 46 * u}, "Повтор", repeatOne)) repeatOne = !repeatOne;
        }
        EndDrawing();
    }
    running = false; player.join();
    CloseWindow();
    return 0;
}
