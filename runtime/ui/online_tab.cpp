// The Online tab of the F1 menu: the public games (join one at a press, or host one), the player's name, the server address, the key bindings of the chat, the wheel, the
// player list and the answers to requests, the pad buttons of the wheel, and the wheel and chat options. Plain ImGui
// widgets over cfg_get / cfg_set (TOTK_NET_*); the keys are saved to totk.ini a moment after the last change.
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "imgui.h"
#include "ui/online_ui.h"
#include "ui/option_rows.h"

extern "C" {
#include "cfg.h"
#include "input.h"
#include "input_map.h"
}

static bool g_capture_typing;   // a text field or a key capture has the keyboard: the menu keeps Esc, Q and E for it

extern "C" int online_tab_modal(void) { return g_capture_typing; }

static const char *cfg_or(const char *key, const char *def) {
    const char *v = cfg_get(key);
    return v && *v ? v : def;
}

static void set(const char *key, const char *value) {
    cfg_set(key, value);
    opt_save_soon();
}

static void text_row(const char *label, const char *key, const char *def, const char *hint, bool *typing,
                     ImGuiInputTextFlags flags = 0) {
    static char buf[128];
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetWindowWidth() * 0.34f);
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    char id[64];
    snprintf(id, sizeof id, "##%s", key);
    snprintf(buf, sizeof buf, "%s", cfg_or(key, def));
    if (ImGui::InputTextWithHint(id, hint, buf, sizeof buf, flags)) set(key, buf);
    if (ImGui::IsItemActive()) *typing = true;
}

static const char *chord_label(const char *v, char *out, size_t n) {
    static const struct { const char *k, *label; } names[] = {
        {"a", "A"}, {"b", "B"}, {"x", "X"}, {"y", "Y"}, {"lstick", "Left stick click"}, {"rstick", "Right stick click"},
        {"l", "L"}, {"r", "R"}, {"zl", "ZL"}, {"zr", "ZR"}, {"plus", "Plus"}, {"start", "Plus"}, {"minus", "Minus"},
        {"back", "Minus"}, {"left", "D-pad left"}, {"up", "D-pad up"}, {"right", "D-pad right"}, {"down", "D-pad down"}};
    if (!strcmp(v, "none")) return "Off";
    char buf[96];
    snprintf(buf, sizeof buf, "%s", v);
    out[0] = 0;
    for (char *t = strtok(buf, "+, "); t; t = strtok(nullptr, "+, "))
        for (auto &nm : names)
            if (!strcmp(t, nm.k)) {
                if (out[0]) strncat(out, " + ", n - strlen(out) - 1);
                strncat(out, nm.label, n - strlen(out) - 1);
            }
    return out;
}

static const struct { int bit; const char *name; } kPadNames[] = {
    {B_A, "a"}, {B_B, "b"}, {B_X, "x"}, {B_Y, "y"}, {B_STICK_L, "lstick"}, {B_STICK_R, "rstick"}, {B_L, "l"}, {B_R, "r"},
    {B_ZL, "zl"}, {B_ZR, "zr"}, {B_PLUS, "plus"}, {B_MINUS, "minus"}, {B_LEFT, "left"}, {B_UP, "up"}, {B_RIGHT, "right"},
    {B_DOWN, "down"}};

// The public games: the lobby's list of rooms anyone can join without a code, and hosting one (net/net_lobby.c).
static void public_games(float scale) {
    static NetRoom rooms[NET_MAX_ROOMS];
    static uint8_t picked[32];       // the locked room whose password row is open
    static bool picking;
    static char room_pw[64];
    static char note[NET_TEXT_MAX];  // why the last press did nothing
    static bool want_best;           // "Play now" was pressed before the list was there
    int n = 0;
    uint32_t age = 0;
    const char *status = "";
    NetRoomsState rs = net_rooms(rooms, NET_MAX_ROOMS, &n, &status, &age);
    // The list refreshes itself while this tab is on the screen: at once, then every 10 s (30 s after a failure).
    bool lobby = *net_lobby() != 0;
    if (lobby && (rs == NET_ROOMS_NONE || age > (rs == NET_ROOMS_FAILED ? 30000u : 10000u))) net_rooms_refresh();
    bool offline = net_state() == NET_OFFLINE;
    const char *player = cfg_or("TOTK_NET_NAME", "Player");

    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Public games");
    ImGui::TextWrapped("Open to everyone, no code needed. Play now joins the liveliest room with a free place.");

    ImGui::BeginDisabled(!offline || !lobby);
    bool play = ImGui::Button("Play now");
    ImGui::SameLine();
    if (ImGui::Button("Host a public game")) {
        want_best = false;
        char def[NET_NAME_MAX + 16];
        snprintf(def, sizeof def, "%s's room", player);
        snprintf(note, sizeof note, "%s", net_host_public(player, cfg_or("TOTK_NET_ROOM_NAME", def),
                                                          atoi(cfg_or("TOTK_NET_ROOM_SIZE", "8"))));
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(!lobby || rs == NET_ROOMS_LOADING);
    if (ImGui::Button("Refresh")) net_rooms_refresh();
    ImGui::EndDisabled();
    if (play) {
        note[0] = 0;
        want_best = true;
        if (rs == NET_ROOMS_FAILED) net_rooms_refresh();
    }
    if (want_best && !offline) want_best = false;
    if (want_best && rs == NET_ROOMS_READY) {
        want_best = false;
        int best = net_rooms_best(rooms, n);
        if (best < 0) snprintf(note, sizeof note, "No open room has a free place right now: host one, others will find it.");
        else if (!net_room_join(&rooms[best], player, "")) snprintf(note, sizeof note, "The connection could not be started.");
    } else if (want_best && rs == NET_ROOMS_FAILED && !play) {
        want_best = false;
    }
    if (note[0]) ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.35f, 1), "%s", note);

    if (!lobby) ImGui::TextDisabled("No lobby is set: enter its address below.");
    else if (rs == NET_ROOMS_FAILED) ImGui::TextDisabled("%s", status);
    else if (rs != NET_ROOMS_READY) ImGui::TextDisabled("Looking for rooms...");
    else if (!n) ImGui::TextDisabled("No public room is open right now.");
    bool scrolls = n > 8;   // a long list scrolls by itself, so what is below it stays near
    if (rs != NET_ROOMS_FAILED && n > 0 &&
        ImGui::BeginTable("##rooms", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                                            (scrolls ? ImGuiTableFlags_ScrollY : ImGuiTableFlags_None),
                          ImVec2(0, scrolls ? ImGui::GetFrameHeightWithSpacing() * 8.0f : 0))) {
        if (scrolls) ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Room", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthFixed, 90.0f * scale);
        ImGui::TableSetupColumn("Entry", ImGuiTableColumnFlags_WidthFixed, 120.0f * scale);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 90.0f * scale);
        ImGui::TableHeadersRow();
        for (int i = 0; i < n; i++) {
            const NetRoom &r = rooms[i];
            bool full = r.players >= r.max_players;
            ImGui::PushID(i);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(r.name);
            ImGui::TableNextColumn();
            ImGui::Text("%d / %d", r.players, r.max_players);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(!r.fits ? "other version" : full ? "full" : r.locked ? "password" : "open");
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!offline || !r.fits || full);
            if (ImGui::SmallButton("Join")) {
                want_best = false;
                note[0] = 0;
                if (r.locked) {
                    memcpy(picked, r.key, sizeof picked);
                    picking = true;
                    room_pw[0] = 0;
                } else if (!net_room_join(&r, player, "")) {
                    snprintf(note, sizeof note, "The connection could not be started.");
                }
            }
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (picking) {
        int at = -1;
        for (int i = 0; i < n; i++)
            if (!memcmp(rooms[i].key, picked, sizeof picked)) at = i;
        if (at < 0 || !offline) {
            picking = false;
        } else {
            ImGui::AlignTextToFramePadding();
            ImGui::Text("Password of %s", rooms[at].name);
            ImGui::SameLine(ImGui::GetWindowWidth() * 0.34f);
            ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.3f);
            bool go = ImGui::InputText("##room_pw", room_pw, sizeof room_pw,
                                       ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::IsItemActive()) g_capture_typing = true;
            ImGui::SameLine();
            go |= ImGui::Button("Join##locked");
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) picking = false;
            if (go) {
                if (!net_room_join(&rooms[at], player, room_pw)) snprintf(note, sizeof note, "The connection could not be started.");
                picking = false;
                memset(room_pw, 0, sizeof room_pw);
            }
        }
    }
    text_row("Name of your room", "TOTK_NET_ROOM_NAME", "", "shown to everyone when you host", &g_capture_typing);
    int size = atoi(cfg_or("TOTK_NET_ROOM_SIZE", "8"));
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    if (ImGui::SliderInt("Places in your room", &size, 2, 32)) {
        char v[16];
        snprintf(v, sizeof v, "%d", size);
        set("TOTK_NET_ROOM_SIZE", v);
    }
    text_row("Lobby", "TOTK_NET_LOBBY", "", *net_lobby() ? net_lobby() : "host:port", &g_capture_typing);
    ImGui::Spacing();
}

void online_tab(float scale, float bottom) {
    g_capture_typing = false;
    static int capturing = -1;      // which key row waits for a key; 100 the pad chord
    static uint64_t chord_seen;      // buttons seen held during a pad capture
    ImGui::BeginChild("##online_page", ImVec2(0, -bottom), ImGuiChildFlags_None, ImGuiWindowFlags_None);

    public_games(scale);

    // ---- connection
    NetState st = net_state();
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Connection");
    if (!net_enabled()) {
        ImGui::TextWrapped("Join a public game above, or enter a server address below. Without either the game stays single-player.");
    } else {
        ImGui::Text("Status: %s", st == NET_ONLINE ? "online" : st == NET_CONNECTING ? "connecting..." : "offline");
        ImGui::SameLine();
        if (st == NET_OFFLINE) {
            const char *ad = cfg_get("TOTK_NET_ADDRESS");
            ImGui::BeginDisabled(!(ad && *ad) && strcmp(cfg_or("TOTK_NET_FAKE", "0"), "1"));
            if (ImGui::Button("Connect")) online_connect_now();
            ImGui::EndDisabled();
        } else if (ImGui::Button("Disconnect")) {
            net_disconnect();
        }
        const char *why = net_status_text();
        if (st == NET_OFFLINE && why && *why) ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.35f, 1), "%s", why);
    }
    text_row("Your name", "TOTK_NET_NAME", "Player", "shown to other players", &g_capture_typing);
    text_row("Server address", "TOTK_NET_ADDRESS", "", "host:port", &g_capture_typing);
    text_row("Password", "TOTK_NET_PASSWORD", "", "the room's password or invite code, if it has one", &g_capture_typing,
             ImGuiInputTextFlags_Password);
    bool ac = cfg_or("TOTK_NET_AUTOCONNECT", "0")[0] == '1';
    if (ImGui::Checkbox("Connect when the game starts", &ac)) set("TOTK_NET_AUTOCONNECT", ac ? "1" : "0");

    // ---- keys
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Keys");
    static const struct { const char *label, *key, *def, *about; } rows[] = {
        {"Open chat", "TOTK_NET_KEY_CHAT", "enter", "Press it, type, Enter sends, Esc closes."},
        {"Wheel menu (hold)", "TOTK_NET_KEY_WHEEL", "v", "Hold it, aim, let go to choose."},
        {"Player list", "TOTK_NET_KEY_LIST", "p", "Shows or hides the list of players."},
        {"Accept a request", "TOTK_NET_KEY_ACCEPT", "y", "Answers the oldest teleport or team request."},
        {"Refuse a request", "TOTK_NET_KEY_REFUSE", "n", "Refuses it."},
    };
    for (int i = 0; i < 5; i++) {
        ImGui::PushID(i);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(rows[i].label);
        ImGui::SameLine(ImGui::GetWindowWidth() * 0.34f);
        char shown[48];
        const char *cur = cfg_or(rows[i].key, rows[i].def);
        if (capturing == i) snprintf(shown, sizeof shown, "Press a key...");
        else snprintf(shown, sizeof shown, "%s", !strcmp(cur, "none") ? "Unbound" : cur);
        if (capturing != i) for (char *p = shown; *p; p++) *p = (char)toupper((unsigned char)*p);
        if (ImGui::Button(shown, ImVec2(ImGui::GetWindowWidth() * 0.2f, 0))) capturing = capturing == i ? -1 : i;
        ImGui::SameLine();
        ImGui::TextDisabled("%s", rows[i].about);
        if (capturing == i) {
            g_capture_typing = true;
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                capturing = -1;
            } else if (ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_Backspace, false)) {
                set(rows[i].key, "none");
                capturing = -1;
            } else {
                for (int k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k++) {
                    if (!strcmp(online_key_name(k), "none") || !ImGui::IsKeyPressed((ImGuiKey)k, false)) continue;
                    set(rows[i].key, online_key_name(k));
                    capturing = -1;
                    break;
                }
            }
        }
        ImGui::PopID();
    }
    // the pad buttons of the wheel
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Wheel on a controller");
        ImGui::SameLine(ImGui::GetWindowWidth() * 0.34f);
        char lab[160];
        const char *cur = cfg_or("TOTK_NET_PAD_WHEEL", "down");
        if (capturing == 100) snprintf(lab, sizeof lab, "Hold the buttons...");
        else chord_label(cur, lab, sizeof lab);
        if (ImGui::Button(lab, ImVec2(ImGui::GetWindowWidth() * 0.2f, 0))) {
            capturing = capturing == 100 ? -1 : 100;
            chord_seen = 0;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("Hold these buttons together. Click, hold them, let go.");
        if (capturing == 100) {
            g_capture_typing = true;
            uint64_t b = 0;
            int32_t lx, ly;
            input_pad_read(&b, &lx, &ly);
            if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
                capturing = -1;
            } else if (b) {
                chord_seen |= b;
            } else if (chord_seen) {   // everything let go: the buttons held together are the chord
                char v[96] = "";
                for (auto &pn : kPadNames)
                    if (chord_seen & (1ull << pn.bit)) {
                        if (v[0]) strncat(v, "+", sizeof v - strlen(v) - 1);
                        strncat(v, pn.name, sizeof v - strlen(v) - 1);
                    }
                set("TOTK_NET_PAD_WHEEL", v);
                capturing = -1;
            }
        }
    }
    if (ImGui::Button("Reset keys")) {
        for (auto &r : rows) set(r.key, r.def);
        set("TOTK_NET_PAD_WHEEL", "down");
        set("TOTK_NET_WHEEL_HOLD_MS", "350");
        capturing = -1;
    }
    ImGui::TextDisabled("While a key is waiting, Delete clears it and Esc cancels. The wheel key never reaches the game while online.");

    // ---- options
    ImGui::Spacing();
    ImGui::TextColored(ImVec4(0.93f, 0.76f, 0.33f, 1), "Wheel and chat");
    int ws = atoi(cfg_or("TOTK_NET_WHEEL_SCALE", "100"));
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    if (ImGui::SliderInt("Wheel size", &ws, 60, 150, "%d %%")) {
        char v[16];
        snprintf(v, sizeof v, "%d", ws);
        set("TOTK_NET_WHEEL_SCALE", v);
    }
    int hold = atoi(cfg_or("TOTK_NET_WHEEL_HOLD_MS", "350"));
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    if (ImGui::SliderInt("Controller hold time", &hold, 0, 2000, "%d ms")) {
        char v[16];
        snprintf(v, sizeof v, "%d", hold);
        set("TOTK_NET_WHEEL_HOLD_MS", v);
    }
    int fade = atoi(cfg_or("TOTK_NET_CHAT_FADE", "10"));
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    if (ImGui::SliderInt("Chat fades after", &fade, 3, 30, "%d s")) {
        char v[16];
        snprintf(v, sizeof v, "%d", fade);
        set("TOTK_NET_CHAT_FADE", v);
    }
    int lines = atoi(cfg_or("TOTK_NET_CHAT_LINES", "10"));
    ImGui::SetNextItemWidth(ImGui::GetWindowWidth() * 0.42f);
    if (ImGui::SliderInt("Chat lines shown", &lines, 4, 30)) {
        char v[16];
        snprintf(v, sizeof v, "%d", lines);
        set("TOTK_NET_CHAT_LINES", v);
    }
    const char *fake = cfg_get("TOTK_NET_FAKE");
    if (fake && !strcmp(fake, "1")) {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(0.62f, 0.64f, 0.58f, 1),
                           "TOTK_NET_FAKE=1: an invented server is playing. F7 and F6 hop the player 25 m to the east or west.");
    }
    ImGui::EndChild();
}
