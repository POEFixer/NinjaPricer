// NinjaPricer: prices on dropped items, inventories, shops, chests and Runeshape rewards. The host loads
// the prices; the plugin only asks ctx()->Prices.
//
// After editing lang/en.json run python tools/plugin_i18n/gen.py Plugins/NinjaPricer (it writes
// lang_en.generated.h, the English every language falls back to: PluginI18n.h).

#include "../../POEFixer/plugin_sdk/PluginSDK.h"
#include "lang_en.generated.h"   // once per DLL, after PluginSDK.h
#include "../../POEFixer/plugin_sdk/PluginInfoWindow.h"
#include "../../POEFixer/plugin_sdk/PluginUi.h"   // the kit's look for the hotkey rows
#include "../../POEFixer/imgui/imgui.h"
#include <d3d11.h>
#include <sal.h>

// stb_image reads the icon PNGs; its implementation lives in this one translation unit.
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../../POEFixer/imgui/stb_image.h"

#include "lib/nlohmann/json.hpp"
#include "RuneshapeLabel.h"
#include "SettingsFile.h"

#include <array>
#include <fstream>
#include <filesystem>
#include <string>
#include <string_view>
#include <chrono>
#include <unordered_map>
#include <unordered_set>
#include <map>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace I18n = PluginSDK::I18n;

// Three intervals of the price memo (NinjaPricerPlugin::kIconRetryInterval, kSafetyFlushInterval,
// ReadRetry). tools/ninja_pricer_test shortens them to see them pass within a test; the plugin keeps
// these.
#ifndef NINJA_PRICER_ICON_RETRY_MS
#define NINJA_PRICER_ICON_RETRY_MS 15000
#endif
#ifndef NINJA_PRICER_SAFETY_FLUSH_MS
#define NINJA_PRICER_SAFETY_FLUSH_MS 30000
#endif
#ifndef NINJA_PRICER_READ_RETRY_MS
#define NINJA_PRICER_READ_RETRY_MS 500
#endif

// Helpers for the translated texts (see Plugins/ExamplePlugin/examples/Text.h).
namespace NinjaPricerText {

// printf for a TrF argument: Num("%.1f", value). The format is code, never a translation.
inline std::string Num(_In_z_ _Printf_format_string_ const char* format, ...) {
    char buf[128];
    va_list args;
    va_start(args, format);
    std::vsnprintf(buf, sizeof(buf), format, args);
    va_end(args);
    return buf;
}

// One line of a text TrF built (TextUnformatted: a translation is no format).
inline void Show(const std::string& text) { ImGui::TextUnformatted(text.c_str()); }

// A wrapped tooltip for the item just drawn, while it is hovered.
inline void Tooltip(const char* text) {
    if (!ImGui::IsItemHovered()) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

inline const char* YesNo(bool value) { return value ? I18n::Tr("common_yes") : I18n::Tr("common_no"); }

} // namespace NinjaPricerText

using NinjaPricerText::Num;
using NinjaPricerText::Show;

// The Ritual shop ("Favours" window): an id the host gives the shop's grid, not an inventory of the game.
// Equal to PSDK_INVENTORY_ID_RITUAL_SHOP.
static constexpr int kRitualShopInventoryId = 10001;

// The open tab of an NPC shop, the "Buy or Sell" window (desktop 392+): town vendors, gamblers, the vendors
// some maps hold, and other players' shops. Never in GetAll(): it is asked for by its id, and every full
// scan reads it for 5 s after that. An older host never answers it.
static constexpr int kNpcShopInventoryId = PSDK_INVENTORY_ID_NPC_SHOP;

// The open item window of a chest, the game's "GenericItemContainer" (desktop 415+): the War Spoils reward
// chest ("Take 1 item") and other chests that show their items in a window. Every full scan reads it while
// the window is open, but like the NPC shop it is never in GetAll(): a Ctrl+click there takes the item, so
// what walks GetAll() must not see it. An older host never answers it. Keep in sync with
// kItemContainerInventoryId in POEFixer/game_client/GameClientData.h (not in the plugin SDK headers yet).
static constexpr int kItemContainerInventoryId = 10004;

// Equipped player and mercenary gear and the flask belt. A full Scan(-1) never reads their items, yet the
// flask belt sits on the HUD, so its grid is valid all the time. Keep in sync with
// IsPricingSkippedInventory in POEFixer/game_client/GameClient_Inventory.cpp.
static bool IsEquippedInventoryId(int inventoryId) {
    switch (inventoryId) {
        case 2:  case 3:  case 4:  case 5:  case 6:  case 7:  case 8:   // body/weapon/offhand/helm/amulet/rings
        case 9:  case 10: case 11: case 12: case 15: case 16:           // gloves/boots/belt/flask/weapon2/offhand2
        case 80: case 81: case 102:                                     // weapon3/offhand3/ring3
        case 84: case 85: case 86: case 87: case 88: case 89:           // mercenary equipped
            return true;
        default:
            return false;
    }
}

enum class UiPricePosition : int {
    TopLeft = 0,
    TopRight = 1,
    BottomLeft = 2,
    BottomRight = 3,
};
static constexpr const char* kUiPositionKeys[] = {
    I18n::Key("position_top_left"), I18n::Key("position_top_right"),
    I18n::Key("position_bottom_left"), I18n::Key("position_bottom_right"),
};

enum class GroundPricePosition : int {
    Top = 0,
    Bottom = 1,
    Left = 2,
    Right = 3,
};
static constexpr const char* kGroundPositionKeys[] = {
    I18n::Key("position_top"), I18n::Key("position_bottom"),
    I18n::Key("position_left"), I18n::Key("position_right"),
};

// "2.5 D", or "2.5" and the currency's icon.
enum class PriceDisplayStyle : int {
    Image = 0,
    Text  = 1,
};
static constexpr const char* kPriceDisplayStyleKeys[] = {
    I18n::Key("style_image"), I18n::Key("style_text"),
};

// The order of kMinimumPriceKeys, of the names in ShouldShowPrice and of the icon files in
// LoadCurrencyTexture; saved in the settings as this number.
enum class DisplayCurrency : int {
    Divine  = 0,
    Exalted = 1,
    Chaos   = 2,
};

// What holding the hold hotkey does to everything the plugin draws.
enum class HoldKeyMode : int {
    HideWhileHeld = 0,   // drawn as usual, gone while the key is held (default)
    ShowWhileHeld = 1,   // hidden, drawn only while the key is held
};

static constexpr const char* kMinimumPriceKeys[] = { "divine", "exalted", "chaos" };
static constexpr const char* kMinimumPriceLabelKeys[] = {
    I18n::Key("display_minimum_divine"), I18n::Key("display_minimum_exalted"),
    I18n::Key("display_minimum_chaos"),
};

// The price categories that hold unique items, as the host names them (its Prices::IsUniqueCategory).
inline constexpr std::array<std::string_view, 7> kUniqueCategories = {
    "accessory", "armour", "flask", "jewel", "map", "weapon", "sanctum",
};

// A price in one of them is drawn only for an item of rarity 3 (unique).
static bool IsUniqueCategory(std::string_view category) {
    return std::find(kUniqueCategories.begin(), kUniqueCategories.end(), category) != kUniqueCategories.end();
}

static const char* GetCurrencySuffix(DisplayCurrency c) {
    switch (c) {
    case DisplayCurrency::Divine:  return "D";
    case DisplayCurrency::Exalted: return "E";
    case DisplayCurrency::Chaos:   return "C";
    default: return "?";
    }
}

static std::string FormatPriceLocal(float value, DisplayCurrency currency) {
    char buf[32];
    const char* suffix = GetCurrencySuffix(currency);
    if (value >= 10000.0f) {
        float k = value / 1000.0f;
        if (k >= 10.0f) snprintf(buf, sizeof(buf), "%.0fk %s", k, suffix);
        else            snprintf(buf, sizeof(buf), "%.1fk %s", k, suffix);
    } else if (value >= 1000.0f) {
        snprintf(buf, sizeof(buf), "%.1fk %s", value / 1000.0f, suffix);
    } else if (value >= 100.0f) {
        snprintf(buf, sizeof(buf), "%.0f %s", value, suffix);
    } else if (value >= 1.0f) {
        snprintf(buf, sizeof(buf), "%.1f %s", value, suffix);
    } else if (value >= 0.01f) {
        snprintf(buf, sizeof(buf), "%.2f %s", value, suffix);
    } else {
        snprintf(buf, sizeof(buf), "%.3f %s", value, suffix);
    }
    return buf;
}

static std::string FormatPriceNumberLocal(float value) {
    char buf[32];
    if (value >= 10000.0f) {
        float k = value / 1000.0f;
        if (k >= 10.0f) snprintf(buf, sizeof(buf), "%.0fk", k);
        else            snprintf(buf, sizeof(buf), "%.1fk", k);
    } else if (value >= 1000.0f) snprintf(buf, sizeof(buf), "%.1fk", value / 1000.0f);
    else if (value >= 100.0f)  snprintf(buf, sizeof(buf), "%.0f", value);
    else if (value >= 1.0f)    snprintf(buf, sizeof(buf), "%.1f", value);
    else if (value >= 0.01f)   snprintf(buf, sizeof(buf), "%.2f", value);
    else                       snprintf(buf, sizeof(buf), "%.3f", value);
    return buf;
}

static ImU32 GetPriceColorLocal(float chaosValue, float divineInChaos) {
    float divEquiv = (divineInChaos > 0) ? chaosValue / divineInChaos : 0.0f;
    if (divEquiv >= 1.0f)  return IM_COL32(255, 215, 0, 255);   // Gold
    if (divEquiv >= 0.1f)  return IM_COL32(255, 255, 255, 255); // White
    return IM_COL32(180, 180, 180, 255);                          // Gray
}

static float GetDisplayValue(const PluginSDK::PriceResult& r, DisplayCurrency c) {
    switch (c) {
    case DisplayCurrency::Divine:  return r.divine;
    case DisplayCurrency::Exalted: return r.exalt;
    case DisplayCurrency::Chaos:   return r.chaos;
    default: return r.chaos;
    }
}

namespace NinjaPricerHotkeys {

using KeyState = std::array<bool, 256>;

// Capture() results besides a virtual-key code to bind.
inline constexpr int kWaiting = 0;
inline constexpr int kCancel = -1;

// Capture starts from a mouse click on the settings button. Every key already down is ignored until it is
// released and pressed again, so the click itself (also a right click on an overlay host) cannot become the
// hotkey.
inline void Arm(KeyState& ignoredDown, const KeyState& down) {
    ignoredDown = down;
}

// A capture waits only while its row is drawn: a row not drawn for this long (the menu hidden with
// its hotkey, another tab) has left it.
inline constexpr uint64_t kAbandonedAfterMs = 500;
inline bool Abandoned(uint64_t rowDrawnAtMs, uint64_t nowMs) { return nowMs - rowDrawnAtMs > kAbandonedAfterMs; }

// Keyboard keys carry the kit's English names (PluginUi::KeyName, as in every plugin), mouse buttons and
// "None" the kit's texts in the program language. The punctuation keys depend on the keyboard layout
// (VK_OEM_1 prints ";" in US and an umlaut in German): they show the character they print. Windows' own key
// names are not used: GetKeyNameTextW names the arrows, Insert, Delete, Home, End and Page Up / Down after
// the numpad keys ("Num 8"), Num Lock "Pause" and the media keys by a letter. A key without a name is never
// bound, and no text shows a key code: it tells the user nothing.

// The punctuation keys whose character the keyboard layout decides (VK_OEM_1..VK_OEM_8, VK_OEM_PLUS / COMMA
// / MINUS / PERIOD, VK_OEM_102, the Brazilian ABNT keys, 0xE1).
inline bool IsLayoutCharKey(int vk) {
    return (vk >= 0xBA && vk <= 0xC2) || (vk >= 0xDB && vk <= 0xDF) || vk == 0xE1 || vk == 0xE2;
}

// The character that the keyboard layout of the window in front puts on a punctuation key (upper case,
// UTF-8); "" when it puts none.
inline std::string LayoutCharName(int vk) {
    if (!IsLayoutCharKey(vk)) return {};
    const HWND front = GetForegroundWindow();
    const HKL layout = GetKeyboardLayout(front ? GetWindowThreadProcessId(front, nullptr) : 0);
    // The top bit marks a dead key (a diacritic such as ^ or ´): its character still names it.
    wchar_t ch = static_cast<wchar_t>(MapVirtualKeyExW(static_cast<UINT>(vk), MAPVK_VK_TO_CHAR, layout) & 0x7FFFFFFF);
    if (ch <= 0x20 || ch == 0x7F) return {};
    CharUpperBuffW(&ch, 1);
    char utf8[8] = {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, &ch, 1, utf8, sizeof(utf8) - 1, nullptr, nullptr);
    return n > 0 ? std::string(utf8, static_cast<size_t>(n)) : std::string();
}

// The kit names this code itself: its key table, the mouse buttons, the side-specific modifiers.
inline bool KitNames(int vk) {
    switch (vk) {
    case 0x01: case 0x02: case 0x04: case 0x05: case 0x06:
    case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: case 0xA5:
        return true;
    default: break;
    }
    int count = 0;
    const PluginUi::detail::KeyRow* rows = PluginUi::detail::KeyTable(count);
    for (int i = 0; i < count; ++i)
        if (rows[i].vk == vk) return true;
    return false;
}

// The media, browser and Japanese / Korean input keys the kit's table lacks.
inline const char* ExtraKeyName(int vk) {
    switch (vk) {
    case VK_CLEAR: return "Clear";   // Num 5 with Num Lock off
    case 0x15: return "Kana/Hangul";   // VK_KANA / VK_HANGUL
    case 0x19: return "Kanji/Hanja";   // VK_KANJI / VK_HANJA
    case VK_CONVERT: return "Convert";
    case VK_NONCONVERT: return "Non-convert";
    case 0xF2: return "Katakana/Hiragana";   // VK_OEM_COPY on a Japanese keyboard
    case 0xF3: case 0xF4: return "Hankaku/Zenkaku";   // VK_OEM_AUTO / VK_OEM_ENLW
    case VK_SLEEP: return "Sleep";
    case VK_LAUNCH_MAIL: return "Mail";
    case VK_LAUNCH_MEDIA_SELECT: return "Media";
    case VK_LAUNCH_APP1: return "Launch App 1";
    case VK_LAUNCH_APP2: return "Launch App 2";
    case VK_VOLUME_MUTE: return "Volume Mute";
    case VK_VOLUME_DOWN: return "Volume Down";
    case VK_VOLUME_UP: return "Volume Up";
    case VK_MEDIA_NEXT_TRACK: return "Next Track";
    case VK_MEDIA_PREV_TRACK: return "Previous Track";
    case VK_MEDIA_STOP: return "Stop";
    case VK_MEDIA_PLAY_PAUSE: return "Play/Pause";
    case VK_BROWSER_REFRESH: return "Browser Refresh";
    case VK_BROWSER_STOP: return "Browser Stop";
    case VK_BROWSER_SEARCH: return "Browser Search";
    case VK_BROWSER_FAVORITES: return "Browser Favorites";
    case VK_BROWSER_HOME: return "Browser Home";
    default: return nullptr;
    }
}

// The plugin can name this key (and so may bind it).
inline bool HasKeyName(int vk) {
    return !LayoutCharName(vk).empty() || ExtraKeyName(vk) != nullptr || KitNames(vk);
}

// The bound key's name. Only a code an older version bound and nothing names any more falls
// back to the kit's "Key {code}".
inline std::string KeyName(int vk) {
    if (std::string ch = LayoutCharName(vk); !ch.empty()) return ch;
    if (const char* extra = ExtraKeyName(vk)) return extra;
    return PluginUi::KeyName(vk);
}

// Esc cancels. Any other fresh key the plugin can name, or a mouse button (right, middle, 4, 5), is the
// binding; a key without a name is ignored and the row keeps waiting, as in the kit's HotkeyCapture. The
// left button never binds: it clicks the settings (a left click elsewhere cancels, which the caller sees
// through ImGui, as the kit does).
inline int Capture(const KeyState& down, KeyState& ignoredDown) {
    for (size_t i = 0; i < ignoredDown.size(); ++i) {
        if (ignoredDown[i] && !down[i]) ignoredDown[i] = false;
    }

    auto pressed = [&](int vk) {
        return vk >= 0 && vk < static_cast<int>(down.size()) &&
               down[static_cast<size_t>(vk)] && !ignoredDown[static_cast<size_t>(vk)];
    };
    if (pressed(VK_ESCAPE)) return kCancel;

    // Checked by themselves: the keyboard scan below starts at VK_BACK (0x08).
    for (const int vk : { VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 }) {
        if (pressed(vk)) return vk;
    }
    for (int vk = 0x08; vk < 0xFF; ++vk) {
        if (pressed(vk) && HasKeyName(vk)) return vk;
    }
    return kWaiting;
}

inline KeyState ReadKeyState() {
    KeyState down{};
    for (int vk = 0; vk < static_cast<int>(down.size()); ++vk)
        down[static_cast<size_t>(vk)] = (GetAsyncKeyState(vk) & 0x8000) != 0;
    return down;
}

} // namespace NinjaPricerHotkeys

namespace NinjaPricerUi {

// Width of a radio button with this label ("###id" excluded).
inline float RadioWidth(const char* label) {
    return ImGui::GetFrameHeight() + ImGui::GetStyle().ItemInnerSpacing.x + ImGui::CalcTextSize(label, nullptr, true).x;
}

// The narrowest hotkey row: the key button at its 7 em minimum and Clear beside it.
inline float HotkeyButtonsMinWidth() {
    return ImGui::GetFontSize() * 7.0f + ImGui::GetStyle().ItemSpacing.x +
           PluginUi::ButtonWidth(PluginSDK::I18n::KitText("plugin_kit_clear", "Clear"));
}

// A block of label-left rows on one measured column (PluginUi::LabelColumn) while the tab has room for the
// column and the rows' narrowest controls; otherwise each label on its own line with its controls indented
// under it, so that a narrow tab, a large font or a long translation never pushes a control past the tab's
// edge. Build it where the block starts, every frame.
class LabelRows {
public:
    LabelRows(std::initializer_list<const char*> labels, float narrowestControls)
        : m_Column(labels), m_X0(ImGui::GetCursorPosX()),
          m_Stacked(ImGui::GetContentRegionAvail().x < m_Column.Width() + narrowestControls) {}

    // Draws the label and leaves the cursor where the row's controls start.
    void Row(const char* label) const {
        if (!m_Stacked) {
            m_Column.RowNoWidth(label);
            return;
        }
        ImGui::SetCursorPosX(m_X0);
        ImGui::TextUnformatted(label ? label : "");
        ImGui::SetCursorPosX(ControlsX());
    }
    // Where a row's controls start, also for a control wrapped onto a line of its own.
    float ControlsX() const {
        return m_Stacked ? m_X0 + ImGui::GetStyle().IndentSpacing : m_X0 + m_Column.Width();
    }

private:
    PluginUi::LabelColumn m_Column;
    float m_X0;
    bool m_Stacked;
};

} // namespace NinjaPricerUi

class NinjaPricerPlugin : public PluginSDK::Plugin {
public:
    ~NinjaPricerPlugin() override {
        ReleaseCurrencyTextures();
    }

    const char* GetName() const override { return "Ninja Pricer"; }
    bool WantsOverlay() const override { return true; }

    void OnEnable(bool /*isGameAttached*/) override {
        if (ctx()->ImGuiContext)
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));
        LoadSettings();
        InvalidatePrices();
        ForgetInventoryRead();   // a grid read before the plugin was turned off
        ctx()->Log.Info("[NinjaPricer] Plugin enabled");
    }

    void OnDisable() override {
        EndHotkeyCapture();
        m_Debug = {};
        ReleaseCurrencyTextures();
        ctx()->Log.Info("[NinjaPricer] Plugin disabled");
    }

    void DrawSettings() override {
        if (ctx()->ImGuiContext)
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));

        if (!ImGui::BeginTabBar("##NinjaPricerTabs")) return;

        if (ImGui::BeginTabItem(I18n::TrId("tab_data_source"))) {
            DrawTabDataSource();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(I18n::TrId("tab_display"))) {
            DrawTabDisplaySettings();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(I18n::TrId("tab_overlay"))) {
            DrawTabOverlayToggles();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(I18n::TrId("tab_debug"))) {
            DrawDebugPanel();
            ImGui::EndTabItem();
        }

        ImGui::EndTabBar();
    }

    void DrawTabDataSource() {
        ImGui::Spacing();

        auto st = ctx()->Prices.GetStatus();
        ImGui::TextUnformatted(st.loaded ? I18n::Tr("source_prices_loaded") : I18n::Tr("source_prices_loading"));
        ImGui::SameLine(0.0f, ImGui::GetFontSize());
        Show(I18n::TrF("source_item_count", { { "count", Num("%d", st.totalItems) } }));

        if (st.loaded) {
            ImGui::TextUnformatted(I18n::Tr("source_rates"));
            ImGui::SameLine();
            Show(I18n::TrF("source_rate_divine", { { "value", Num("%.1f", st.divineInChaos) } }));
            ImGui::SameLine();
            ImGui::TextDisabled("|");
            ImGui::SameLine();
            Show(I18n::TrF("source_rate_exalted", { { "value", Num("%.1f", st.exaltedInChaos) } }));
        }
        // Disabled colour with wrapping: TextDisabled never wraps, and this line is wider than the settings
        // window at its default width.
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
        ImGui::TextWrapped("%s", I18n::Tr("source_follows_host"));
        ImGui::PopStyleColor();
    }

    void DrawTabDisplaySettings() {
        ImGui::Spacing();

        ImGui::TextUnformatted(I18n::Tr("display_value_currency"));
        int dc = static_cast<int>(m_DisplayCurrency);
        bool displayChanged = ImGui::RadioButton(I18n::TrId("display_divine"), &dc, 0); ImGui::SameLine();
        displayChanged |= ImGui::RadioButton(I18n::TrId("display_exalted"), &dc, 1); ImGui::SameLine();
        displayChanged |= ImGui::RadioButton(I18n::TrId("display_chaos"), &dc, 2);
        m_DisplayCurrency = static_cast<DisplayCurrency>(dc);

        ImGui::Spacing();
        for (size_t i = 0; i < m_MinimumPrices.size(); ++i) {
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
            if (ImGui::InputFloat(I18n::TrId(kMinimumPriceLabelKeys[i]), &m_MinimumPrices[i], 0.0f, 0.0f, "%.3f")) {
                if (!std::isfinite(m_MinimumPrices[i]) || m_MinimumPrices[i] < 0.0f)
                    m_MinimumPrices[i] = 0.0f;
                displayChanged = true;
            }
        }
        ImGui::TextWrapped("%s", I18n::Tr("display_minimum_hint"));
        ImGui::TextWrapped("%s", I18n::Tr("display_own_currency_hint"));
        if (displayChanged) RefreshDisplay();

        ImGui::Spacing();
        ImGui::TextUnformatted(I18n::Tr("display_price_style"));
        int ps = static_cast<int>(m_PriceDisplayStyle);
        ImGui::RadioButton(I18n::TrId(kPriceDisplayStyleKeys[0]), &ps, 0); ImGui::SameLine();
        ImGui::RadioButton(I18n::TrId(kPriceDisplayStyleKeys[1]), &ps, 1);
        m_PriceDisplayStyle = static_cast<PriceDisplayStyle>(ps);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("display_price_style_hint"));

        ImGui::SliderFloat(I18n::TrId("display_text_size"), &m_TextScale, 0.5f, 2.0f, "%.1f",
                           ImGuiSliderFlags_AlwaysClamp);

        ImGui::Separator();

        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        int uiPos = static_cast<int>(m_UiPricePosition);
        if (ImGui::BeginCombo(I18n::TrId("display_position_inventory"), I18n::Tr(kUiPositionKeys[uiPos]))) {
            for (int i = 0; i < 4; i++) {
                bool selected = (uiPos == i);
                if (ImGui::Selectable(I18n::TrId(kUiPositionKeys[i]), selected))
                    uiPos = i;
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        m_UiPricePosition = static_cast<UiPricePosition>(uiPos);

        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 10.0f);
        int gndPos = static_cast<int>(m_GroundPricePosition);
        if (ImGui::BeginCombo(I18n::TrId("display_position_ground"), I18n::Tr(kGroundPositionKeys[gndPos]))) {
            for (int i = 0; i < 4; i++) {
                bool selected = (gndPos == i);
                if (ImGui::Selectable(I18n::TrId(kGroundPositionKeys[i]), selected))
                    gndPos = i;
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        m_GroundPricePosition = static_cast<GroundPricePosition>(gndPos);
    }

    void BeginHotkeyCapture(int* target) {
        NinjaPricerHotkeys::Arm(m_CaptureIgnoredDown, NinjaPricerHotkeys::ReadKeyState());
        m_CaptureTarget = target;
        m_CaptureRowDrawnAt = GetTickCount64();
        const HWND front = GetForegroundWindow();
        m_CaptureInFront = front && IsOwnWindow(front);
    }

    void EndHotkeyCapture() {
        m_CaptureTarget = nullptr;
        m_CaptureIgnoredDown.fill(false);
        // A key held at this moment (the one just bound, the menu's own) is no press of the Runeshape
        // window's hotkey: it must be released first.
        m_RuneshapeWinHotkeyWasDown = true;
    }

    // A hotkey row waits for a key. A row that is no longer drawn has given up waiting: otherwise it would
    // keep the Runeshape window's hotkey off and bind the first key of the reopened tab.
    bool CaptureActive() {
        if (m_CaptureTarget && NinjaPricerHotkeys::Abandoned(m_CaptureRowDrawnAt, GetTickCount64()))
            EndHotkeyCapture();
        return m_CaptureTarget != nullptr;
    }

    // Another program (the game) came to the front since the row began to wait: the next key is meant for
    // it. Only a change counts: a click on the overlay's menu need not bring it to the front.
    bool CaptureLostFocus() {
        const HWND front = GetForegroundWindow();
        if (!front) return false;
        if (!IsOwnWindow(front)) return m_CaptureInFront;
        m_CaptureInFront = true;
        return false;
    }

    // A hotkey row in the kit's look and behaviour (PluginUi::HotkeyCapture): the bound key's name on a
    // quiet button and a quiet Clear beside it. While it waits, Esc, a left click elsewhere or another
    // program coming to the front cancels. The key is read with GetAsyncKeyState
    // (NinjaPricerHotkeys::Capture), as the plugin reads its hotkeys in the game. One capture at a time
    // across all rows (m_CaptureTarget == &vk).
    void DrawHotkeyButton(const char* idSuffix, int& vk, const char* tip) {
        using PluginSDK::I18n::KitText;
        const bool waiting = CaptureActive() && m_CaptureTarget == &vk;
        if (waiting) m_CaptureRowDrawnAt = GetTickCount64();

        // The ids stay "###hotkey_set_<row>" / "###hotkey_clear_<row>" in every language.
        const std::string text = waiting ? std::string(KitText("plugin_kit_press_key", "Press a key... (Esc cancels)"))
                                         : NinjaPricerHotkeys::KeyName(vk);
        const std::string clearLabel =
            std::string(KitText("plugin_kit_clear", "Clear")) + "###hotkey_clear_" + idSuffix;

        // As wide as its text and at least 7 em (the kit's width), but never past the end of the row with
        // Clear beside it: a text that does not fit (the waiting text of a long language in a narrow tab)
        // ends in "...".
        const ImGuiStyle& style = ImGui::GetStyle();
        const float textWidth = ImGui::CalcTextSize(text.c_str()).x + style.FramePadding.x * 2.0f;
        const float room = ImGui::GetContentRegionAvail().x - style.ItemSpacing.x - PluginUi::ButtonWidth(clearLabel.c_str());
        const float width = (std::max)(ImGui::GetFontSize() * 7.0f, (std::min)(textWidth, room));
        const bool fits = textWidth <= width;
        const std::string label = (fits ? text : std::string()) + "###hotkey_set_" + idSuffix;

        // Idle it reads like a field; waiting it takes the theme's filled button colour. A click while it
        // waits keeps it waiting.
        const bool clicked = waiting ? ImGui::Button(label.c_str(), ImVec2(width, 0.0f))
                                     : PluginUi::SubtleButton(label.c_str(), ImVec2(width, 0.0f));
        const bool hovered = ImGui::IsItemHovered();
        if (!fits) {
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            ImGui::RenderTextEllipsis(ImGui::GetWindowDrawList(),
                                      ImVec2(min.x + style.FramePadding.x, min.y + style.FramePadding.y),
                                      ImVec2(max.x - style.FramePadding.x, max.y), max.x - style.FramePadding.x,
                                      text.c_str(), nullptr, nullptr);
        }
        PluginUi::Tip(tip);

        if (clicked && !waiting) {
            BeginHotkeyCapture(&vk);
        } else if (waiting) {
            if ((ImGui::IsMouseClicked(ImGuiMouseButton_Left) && !hovered) || CaptureLostFocus()) {
                EndHotkeyCapture();   // clicked away (Clear, another row, anywhere, the game)
            } else {
                const int captured =
                    NinjaPricerHotkeys::Capture(NinjaPricerHotkeys::ReadKeyState(), m_CaptureIgnoredDown);
                if (captured == NinjaPricerHotkeys::kCancel) {
                    EndHotkeyCapture();
                } else if (captured != NinjaPricerHotkeys::kWaiting) {
                    vk = captured;
                    EndHotkeyCapture();
                }
            }
        }

        ImGui::SameLine();
        ImGui::BeginDisabled(vk == 0 && !waiting);
        if (PluginUi::SubtleButton(clearLabel.c_str())) {
            if (m_CaptureTarget == &vk) EndHotkeyCapture();
            vk = 0;
        }
        ImGui::EndDisabled();
        PluginUi::Tip(KitText("plugin_kit_clear_tip", "Removes the binding."));
    }

    // The hold hotkey and what holding it does: hide everything the plugin draws (the default) or show it
    // only then. The mode is dimmed while no key is bound.
    void DrawHoldHotkeyRows() {
        const char* keyLabel = I18n::Tr("overlay_hold_key");
        const char* modeLabel = I18n::Tr("overlay_hold_mode");
        const char* hideLabel = I18n::TrId("overlay_hold_to_hide");
        const char* showLabel = I18n::TrId("overlay_hold_to_show");
        const NinjaPricerUi::LabelRows rows({ keyLabel, modeLabel },
            (std::max)({ NinjaPricerUi::HotkeyButtonsMinWidth(), NinjaPricerUi::RadioWidth(hideLabel),
                         NinjaPricerUi::RadioWidth(showLabel) }));

        rows.Row(keyLabel);
        DrawHotkeyButton("hold", m_HoldHotkey, I18n::Tr("hotkey_tip"));

        rows.Row(modeLabel);
        ImGui::BeginDisabled(m_HoldHotkey == 0);
        int mode = static_cast<int>(m_HoldMode);
        ImGui::RadioButton(hideLabel, &mode, static_cast<int>(HoldKeyMode::HideWhileHeld));
        PluginUi::Tip(I18n::Tr("overlay_hold_to_hide_tip"));
        // The second choice goes under the first when the row has no room for it.
        ImGui::SameLine();
        if (ImGui::GetContentRegionAvail().x < NinjaPricerUi::RadioWidth(showLabel)) {
            ImGui::NewLine();
            ImGui::SetCursorPosX(rows.ControlsX());
        }
        ImGui::RadioButton(showLabel, &mode, static_cast<int>(HoldKeyMode::ShowWhileHeld));
        PluginUi::Tip(I18n::Tr("overlay_hold_to_show_tip"));
        ImGui::EndDisabled();
        m_HoldMode = static_cast<HoldKeyMode>(mode);
    }

    // Everything the plugin draws is hidden this frame by the hold hotkey (no key: never).
    bool HiddenByHoldHotkey() const {
        if (m_HoldHotkey == 0) return false;
        const bool held = (GetAsyncKeyState(m_HoldHotkey) & 0x8000) != 0;
        return m_HoldMode == HoldKeyMode::ShowWhileHeld ? !held : held;
    }

    void DrawTabOverlayToggles() {
        ImGui::Spacing();

        ImGui::Checkbox(I18n::TrId("overlay_ground"), &m_ShowGroundPrices);

        ImGui::Checkbox(I18n::TrId("overlay_inventory"), &m_ShowInventoryPrices);

        ImGui::Checkbox(I18n::TrId("overlay_stash"), &m_ShowOtherInventoryPrices);

        ImGui::Checkbox(I18n::TrId("overlay_ritual"), &m_ShowRitualPrices);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_ritual_hint"));

        ImGui::Checkbox(I18n::TrId("overlay_npc_shop"), &m_ShowNpcShopPrices);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_npc_shop_hint"));

        ImGui::Checkbox(I18n::TrId("overlay_item_container"), &m_ShowItemContainerPrices);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_item_container_hint"));

        ImGui::Checkbox(I18n::TrId("overlay_runeshape"), &m_ShowRuneshapePrices);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_runeshape_hint"));

        ImGui::Checkbox(I18n::TrId("overlay_runeshape_window"), &m_ShowRuneshapeWindow);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_runeshape_window_hint"));

        // Always visible, not gated on the checkbox above: the window's hotkey must be found while the
        // window is hidden.
        ImGui::Indent();
        if (ImGui::TreeNode(I18n::TrId("rswin_advanced"))) {
            ImGui::Spacing();

            {
                const char* hotkeyLabel = I18n::Tr("rswin_hotkey");
                const NinjaPricerUi::LabelRows rows({ hotkeyLabel }, NinjaPricerUi::HotkeyButtonsMinWidth());
                rows.Row(hotkeyLabel);
                DrawHotkeyButton("rswin", m_RuneshapeWinHotkey, I18n::Tr("hotkey_tip"));
            }

            ImGui::Checkbox(I18n::TrId("rswin_hide_on_hover"), &m_RuneshapeWinHideOnHover);
            NinjaPricerText::Tooltip(I18n::Tr("rswin_hide_on_hover_tip"));

            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 12.0f);
            ImGui::SliderFloat(I18n::TrId("rswin_opacity"), &m_RuneshapeWinAlpha, 0.1f, 1.0f, "%.2f",
                               ImGuiSliderFlags_AlwaysClamp);

            ImGui::Spacing();
            ImGui::TextUnformatted(I18n::Tr("rswin_price_display"));
            ImGui::SameLine();
            int rsps = static_cast<int>(m_RuneshapeWinPriceStyle);
            ImGui::RadioButton(I18n::TrId("rswin_price_icon"), &rsps, 0);
            ImGui::SameLine();
            ImGui::RadioButton(I18n::TrId("rswin_price_text"), &rsps, 1);
            m_RuneshapeWinPriceStyle = static_cast<PriceDisplayStyle>(rsps);
            ImGui::SameLine();
            ImGui::TextDisabled("%s", I18n::Tr("rswin_price_hint"));

            ImGui::Spacing();
            ImGui::TextDisabled("%s", I18n::Tr("rswin_header_elements"));
            ImGui::Checkbox(I18n::TrId("rswin_color_square"), &m_RsShowHdrColor);
            ImGui::SameLine();
            ImGui::Checkbox(I18n::TrId("rswin_rune_sockets"), &m_RsShowHdrRunes);
            ImGui::SameLine();
            ImGui::Checkbox(I18n::TrId("rswin_best_price"), &m_RsShowHdrBest);

            ImGui::TextDisabled("%s", I18n::Tr("rswin_list_elements"));
            ImGui::Checkbox(I18n::TrId("rswin_reward_icon"), &m_RsShowRowIcon);
            ImGui::SameLine();
            ImGui::Checkbox(I18n::TrId("rswin_reward_name"), &m_RsShowRowName);
            ImGui::SameLine();
            ImGui::Checkbox(I18n::TrId("rswin_reward_quantity"), &m_RsShowRowQty);
            ImGui::Checkbox(I18n::TrId("rswin_reward_price"), &m_RsShowRowPrice);
            ImGui::SameLine();
            ImGui::Checkbox(I18n::TrId("rswin_propagating_runes"), &m_RsShowRowPropRunes);

            ImGui::Spacing();
            ImGui::TreePop();
        }
        ImGui::Unindent();

        ImGui::Checkbox(I18n::TrId("overlay_runeshape_weights"), &m_ShowRuneshapeWeights);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("overlay_runeshape_weights_hint"));

        ImGui::Checkbox(I18n::TrId("overlay_item_icons"), &m_ShowItemIcons);

        ImGui::Checkbox(I18n::TrId("overlay_hide_unfocused"), &m_HideWhenUnfocused);

        ImGui::Separator();

        DrawHoldHotkeyRows();
    }

    void DrawUI() override {
        if (ctx()->ImGuiContext)
            ImGui::SetCurrentContext(static_cast<ImGuiContext*>(ctx()->ImGuiContext));

        // Timed part by part for the self-guard and its log line (FinishFrame).
        const double frameStart = PerfNowMs();
        ++m_FrameIndex;
        m_FrameNow = std::chrono::steady_clock::now();
        m_Frame = FrameStats{};
        m_SectionMs.fill(0.0);
        m_OverlayInputWanted = false;
        DrawFrame();
        // Whatever way DrawFrame ended (hidden, out of the game, no prices, in town): without the Runeshape
        // window in the game this plugin takes no clicks from it.
        if (!m_OverlayInputWanted) ctx()->Overlay.SetWantsOverlayInput(false);
        if (m_Debug.taken && m_FrameNow - m_Debug.drawnAt > std::chrono::seconds(1)) m_Debug = {};
        FinishFrame(PerfNowMs() - frameStart);
    }

    void DrawFrame() {
        if (m_HideWhenUnfocused && !IsGameWindowFocused()) return;

        // Cheap accessors only, never GetSnapshot() here: it copies every entity. Only the ground scan
        // needs entities, and it is paced and cached.
        if (!ctx()->Game.IsAttached()) return;
        if (!ctx()->Game.IsInGame()) return;

        // The Runeshape window's show / hide hotkey, on the press; paused while a hotkey row of the
        // settings waits for a key (CaptureActive). Read before the hold hotkey's gate: with "hold to show"
        // the overlay is hidden most of the time, and the toggle must work then too.
        if (m_RuneshapeWinHotkey != 0 && !CaptureActive()) {
            const bool down = (GetAsyncKeyState(m_RuneshapeWinHotkey) & 0x8000) != 0;
            if (down && !m_RuneshapeWinHotkeyWasDown) {
                m_ShowRuneshapeWindow = !m_ShowRuneshapeWindow;
                SaveSettings();
            }
            m_RuneshapeWinHotkeyWasDown = down;
        }

        if (HiddenByHoldHotkey()) return;

        uint64_t areaChange = ctx()->Game.GetAreaChangeCounter();
        if (areaChange != m_LastAreaChange) {
            m_NameCache.clear();
            ForgetInventoryRead();
            m_PriceCache.clear();
            m_ItemMemo.clear();      // prices and rarities: the items of another area
            m_GroundTags.clear();
            m_GroundResolveCache.clear();
            m_GroundScan.Reset();
            m_RuneshapeListAddr = 0;
            m_RuneshapeWindowAddr = 0;
            m_RuneshapeRows.clear();
            m_RuneshapeScan.Reset();
            m_RsWalk.Stop();               // its elements belong to the old area's UI
            m_RuneshapeClipChain.clear();
            m_RuneshapeDiscover.Reset();   // allow immediate rediscovery in the new area
            m_LastAreaChange = areaChange;
        }

        // Another price source or league moves the revision before its prices are loaded: every kept price
        // goes on that revision, before the loaded gate below.
        const uint64_t priceRevision = ctx()->Prices.GetRevision();
        if (priceRevision != 0 && priceRevision != m_PriceRevisionSeen) {
            InvalidatePrices();
            m_PriceRevisionSeen = priceRevision;
        }

        auto st = ctx()->Prices.GetStatus();
        if (!st.loaded) return;

        m_CachedDivineInChaos  = st.divineInChaos;
        if (st.exaltedInChaos > 0.0f) m_CachedExaltedInChaos = st.exaltedInChaos;

        // A host with a price revision (desktop 371+) moves it on every change of its prices (above). An
        // older one shows a new price set only through its rates, so its prices are also dropped on a
        // timer: they would go stale in an area the player stays in for long (the hideout). An icon that
        // was not on disk when its price was memoised is asked for again by itself (IconDue).
        {
            auto nowPC = std::chrono::steady_clock::now();
            if (st.divineInChaos  != m_PriceCacheDivineSeen ||
                st.exaltedInChaos != m_PriceCacheExaltedSeen ||
                (priceRevision == 0 && nowPC - m_LastPriceCacheFlush > kSafetyFlushInterval)) {
                InvalidatePrices();
                m_PriceCacheDivineSeen  = st.divineInChaos;
                m_PriceCacheExaltedSeen = st.exaltedInChaos;
                m_LastPriceCacheFlush   = nowPC;
            }
        }

        // Summed over the frame by TimedItemLookup, DrawInventoryGrid and DrawnItemPrice.
        m_PerfLookupMs = 0.0;
        m_PerfLookupExact = m_PerfLookupMiss = 0;

        if (m_ShowGroundPrices) {
            // The entities are listed and the new items read on the scan interval only; the kept tags are
            // drawn every frame (WorldToScreen, no memory read). The interval counts from the END of the
            // last scan and never lets two frames in a row scan: a scan slower than its interval cannot
            // turn into a scan on every frame.
            if (m_GroundScan.Due(m_FrameIndex, std::chrono::steady_clock::now(), Interval(m_PerfScanIntervalMs))) {
                const double ts0 = PerfNowMs();
                ScanGroundItems();
                m_SectionMs[kSecGroundScan] = PerfNowMs() - ts0;
                m_GroundScan.Done(m_FrameIndex);
            } else if (m_GroundTagsDirty) {
                RebuildGroundTags();   // the display currency or a minimum changed: no read
            }
            double tg0 = PerfNowMs();
            DrawGroundTags();
            m_PerfGroundMs = PerfNowMs() - tg0;
            m_SectionMs[kSecGroundDraw] = m_PerfGroundMs;
            if (m_PerfGroundMs > m_PerfPeakGroundMs) m_PerfPeakGroundMs = m_PerfGroundMs;
        }

        if (m_ShowInventoryPrices || m_ShowOtherInventoryPrices || m_ShowRitualPrices || m_ShowNpcShopPrices ||
            m_ShowItemContainerPrices) {
            auto now = std::chrono::steady_clock::now();
            if (InventoryReadOutdated(now)) ForgetInventoryRead();   // a read is requested now

            // The read comes this long after the request. It stays shorter than the interval, and the next
            // request waits for it: a request that resets the clock before its read is reached starves the
            // read.
            int readDelayMs = (std::min)(kInvReadDelayMs, m_PerfScanIntervalMs / 2);

            // A full scan costs the host's worker several ms. While no read has shown a grid
            // DrawInventoryOverlays draws (IsDrawnInventory: no priced panel open) for kInvGridLatchMs, one
            // request every kInvIdleScanIntervalMs is enough to notice a panel opening. The latch rides
            // over a read whose kept entries another plugin's targeted scan republished without geometry.
            const bool gridRecentlyValid =
                now - m_LastValidGridRead < std::chrono::milliseconds(kInvGridLatchMs);
            const int scanIntervalMs = gridRecentlyValid
                ? m_PerfScanIntervalMs : (std::max)(m_PerfScanIntervalMs, kInvIdleScanIntervalMs);

            // 1) Request a scan on the interval. Scan() only flags the host's worker (about 0 ms), which
            //    fills the snapshot within about one cycle. The next request waits for the read of the last
            //    one, and is paced so that the next READ starts a whole interval after the last read ENDED:
            //    a slow read (thousands of carried stash items) or a long frame cannot turn the read into
            //    work on every other frame.
            const auto interval = Interval(scanIntervalMs);
            if (!m_InvReadPending && m_InvRequest.Due(m_FrameIndex, now, interval) &&
                (!m_InvRead.Ran() ||
                 now - m_InvRead.End() >= interval - std::chrono::milliseconds(readDelayMs))) {
                double ts0 = PerfNowMs();
                // The shop's id first: the host notes the interest, and the full scan right after it
                // replaces the pending request and reads the shop with everything else. The other way round
                // a separate shop scan could follow and leave the stash grids without geometry.
                if (m_ShowNpcShopPrices && now - m_LastNpcShopRequest > std::chrono::milliseconds(kNpcShopRequestMs)) {
                    ctx()->Inventory.Scan(kNpcShopInventoryId);
                    m_LastNpcShopRequest = now;
                }
                ctx()->Inventory.Scan(-1);
                m_PerfScanCallMs = PerfNowMs() - ts0;
                if (m_PerfScanCallMs > m_PerfPeakScanCallMs) m_PerfPeakScanCallMs = m_PerfScanCallMs;
                m_InvRequest.Done(m_FrameIndex);
                m_InvReadPending = true;
            }

            // 2) Read the result about one worker cycle AFTER the request. A GetAll() in the same call
            //    returns the reading before it, which would show every change a whole interval late.
            if (m_InvReadPending && m_FrameIndex > m_InvRequest.Frame() &&
                now - m_InvRequest.End() >= std::chrono::milliseconds(readDelayMs)) {
                double tg0 = PerfNowMs();
                m_CachedInventories = ctx()->Inventory.GetAll();
                if (m_ShowNpcShopPrices) {
                    PluginSDK::InventorySnapshot shop = ctx()->Inventory.ReadSnapshot(kNpcShopInventoryId);
                    if (shop.Ready && shop.Value.Grid.Valid) m_CachedInventories.push_back(std::move(shop.Value));
                }
                if (m_ShowItemContainerPrices) {
                    PluginSDK::InventorySnapshot box = ctx()->Inventory.ReadSnapshot(kItemContainerInventoryId);
                    if (box.Ready && box.Value.Grid.Valid) m_CachedInventories.push_back(std::move(box.Value));
                }
                m_PerfGetAllMs = PerfNowMs() - tg0;
                m_SectionMs[kSecInvRead] = m_PerfGetAllMs;
                if (m_PerfGetAllMs > m_PerfPeakGetAllMs) m_PerfPeakGetAllMs = m_PerfGetAllMs;
                // Names read from the game for items the snapshot had none for are kept until
                // this read; prices and rarities stay in the item memo (ItemMemo).
                m_LiveNames.clear();
                m_PerfCachedInvCount = static_cast<int>(m_CachedInventories.size());
                int items = 0;
                for (const auto& iv : m_CachedInventories) {
                    items += static_cast<int>(iv.Items.size());
                    if (IsDrawnInventory(iv)) m_LastValidGridRead = now;
                }
                m_PerfCachedItemCount = items;
                m_InvReadPending = false;
                m_InvRead.Done(m_FrameIndex);
            }

            double td0 = PerfNowMs();
            DrawInventoryOverlays();
            m_PerfDrawInvMs = PerfNowMs() - td0;
            m_SectionMs[kSecInvDraw] = m_PerfDrawInvMs;
            if (m_PerfDrawInvMs > m_PerfPeakDrawInvMs) m_PerfPeakDrawInvMs = m_PerfDrawInvMs;
            m_InvShown.Done(m_FrameIndex);
        }

        if (m_PerfLookupMs > m_PerfPeakLookupMs) m_PerfPeakLookupMs = m_PerfLookupMs;

        // Runeshape is map-league content: none of its overlays belong in town or hideout (user request
        // 2026-07-09).
        const bool inTownOrHideout = ctx()->Game.IsTownOrHideout();

        if ((m_ShowRuneshapePrices || m_ShowRuneshapeWeights) && !inTownOrHideout) {
            // With the panel open the scan is cheap (the cached list), so this short interval only makes
            // prices appear and follow sooner. The expensive search of the UI tree has a backoff of its own
            // (FindRuneshapeRowList).
            if (m_RuneshapeScan.Due(m_FrameIndex, std::chrono::steady_clock::now(), Interval(400))) {
                const double tr0 = PerfNowMs();
                ScanRuneshapeRows();
                m_SectionMs[kSecRuneshapeScan] = PerfNowMs() - tr0;
                m_RuneshapeScan.Done(m_FrameIndex);
            } else if (m_RsWalk.Active()) {
                // A panel search an earlier scan started goes on within this frame's budget;
                // the next scan reads the rows of the panel it finds.
                const double tr0 = PerfNowMs();
                AdvanceRuneshapeWalk();
                m_SectionMs[kSecRuneshapeScan] = PerfNowMs() - tr0;
            }
            const double to0 = PerfNowMs();
            DrawRuneshapeOverlay();
            m_SectionMs[kSecRuneshapePanel] = PerfNowMs() - to0;
        }

        if (m_ShowRuneshapeWindow && !inTownOrHideout) {
            const double tw0 = PerfNowMs();
            DrawRuneshapeWindow();
            m_SectionMs[kSecRuneshapeWindow] = PerfNowMs() - tw0;
        }
    }

    void SaveSettings() override {
        const std::string text = SettingsText();
        if (m_SettingsFile.ShouldReadAgain(text)) {
            LoadSettings();
            InvalidatePrices();
        } else {
            m_SettingsFile.Save(text);
        }
    }

private:
    // The rule of every price surface, for the total of the stack or reward. The exact item name is
    // compared: Greater Exalted Orb is not Exalted Orb.
    bool ShouldShowPrice(std::string_view name, float total) const {
        static constexpr std::string_view currencyNames[] = {
            "divine orb", "exalted orb", "chaos orb"
        };
        const int currency = static_cast<int>(m_DisplayCurrency);
        if (currency < 0 || currency >= static_cast<int>(m_MinimumPrices.size())) return false;
        const auto ownCurrency = currencyNames[currency];
        if (name.size() == ownCurrency.size() &&
            std::equal(name.begin(), name.end(), ownCurrency.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == b;
            })) return false;
        return std::isfinite(total) && total >= 0.001f && total >= m_MinimumPrices[currency];
    }

    // Every kept price is stale (a price revision, new rates, the older host's safety flush, a custom price
    // saved): none is drawn from now on. Resolved items and display tags keep prices of their own, so all
    // of them are dropped together. What does not depend on the prices stays: the names, stacks and
    // rarities of the items on the ground, which are only priced again (within the ground scan's budget).
    // Drawn items are priced again within the per-frame budget (TakeResolveBudget).
    void InvalidatePrices() {
        m_PriceCache.clear();
        m_ItemMemo.clear();
        for (auto& entry : m_GroundResolveCache) {
            entry.second.priced = false;
            entry.second.priceable = false;
            entry.second.readFailures = 0;
        }
        m_GroundTags.clear();
        m_RuneshapeRows.clear();
        m_GroundScan.Reset();
        m_RuneshapeScan.Reset();
    }

    // The display currency or a minimum changed: no price is stale, only what is drawn of it. The ground
    // tags are rebuilt from the resolved items (no read); the Runeshape rows keep their value in the
    // display currency, so they are scanned again.
    void RefreshDisplay() {
        m_GroundTagsDirty = true;
        m_RuneshapeRows.clear();
        m_RuneshapeScan.Reset();
    }

    // Nothing read the inventories for a while: the hold hotkey hid the overlay ("hold to show" for
    // minutes), the game was not in front, the prices were not loaded, every inventory price was switched
    // off, or the host paused the plugin. The read may show another stash tab or moved items by now. A
    // frame that is merely long is no such gap: DrawUI frames must have passed without the inventories, or
    // none ran at all for kInvPausedMs (the host's pause).
    bool InventoryReadOutdated(std::chrono::steady_clock::time_point now) const {
        if (!m_InvShown.Ran()) return false;
        const auto gap = now - m_InvShown.End();
        const bool framesPassed = m_FrameIndex > m_InvShown.Frame() + 1;
        return gap > std::chrono::milliseconds(framesPassed ? kInvIdleScanIntervalMs : kInvPausedMs);
    }

    // The inventory read is too old to draw (an area change, InventoryReadOutdated): a read is requested on
    // this frame, and the prices return with it (kInvReadDelayMs).
    void ForgetInventoryRead() {
        m_CachedInventories.clear();
        m_LiveNames.clear();
        m_InvReadPending = false;
        m_InvRequest.Reset();
        m_InvRead.Reset();
    }

    // An interval of the plugin's periodic work, longer while the self-guard holds (FinishFrame).
    std::chrono::milliseconds Interval(int ms) const {
        return std::chrono::milliseconds(static_cast<long long>(ms) * (m_Guarding ? kGuardIntervalFactor : 1));
    }

    // The self-guard: closes the frame DrawUI timed and acts well before the host's DrawUI watchdog does
    // (its budget is 50 ms, its rule plugin_manager/PluginWatchdogLogic.h). Over kSlowFrameMs for
    // kSlowFramesToGuard frames in a row, the plugin lengthens its scan and read intervals (Interval) until
    // DrawUI has stayed under that for kFastFramesToRelax frames, and writes one warning per kSlowWarnEvery
    // to the program log (the customer's "Copy log"): the slowest part of the frame and what it did.
    void FinishFrame(double totalMs) {
        if (totalMs > kSlowFrameMs) {
            ++m_SlowRun;
            m_FastRun = 0;
        } else {
            m_SlowRun = 0;
            ++m_FastRun;
        }
        if (m_SlowRun >= kSlowFramesToGuard) {
            m_Guarding = true;
            const auto now = std::chrono::steady_clock::now();
            if (!m_SlowWarned || now - m_LastSlowWarn >= kSlowWarnEvery) {
                m_SlowWarned = true;
                m_LastSlowWarn = now;
                LogSlowFrame(totalMs);
            }
        } else if (m_Guarding && m_FastRun >= kFastFramesToRelax) {
            m_Guarding = false;
        }
    }

    void LogSlowFrame(double totalMs) const {
        int slowest = 0;
        for (int i = 1; i < kSecCount; ++i)
            if (m_SectionMs[i] > m_SectionMs[slowest]) slowest = i;
        // The ground counts are the last scan's: a scan never runs on two frames in a row, so the frame
        // that logs often has none (and the tags it drew come from the last one).
        char line[768];
        std::snprintf(line, sizeof(line),
            "[NinjaPricer] Slow overlay frames: drawing took %.1f ms, over %.0f ms for %d frames in a row. "
            "Slowest part: %s, %.1f ms. Drawn: %d item grids with %d items, %d price tags on the ground. "
            "The last ground scan (%s) saw %d items on the ground, priced %d and left %d for later scans. "
            "Game reads in this frame: %d item names, %d rarities, "
            "%d item prices (%d items wait for a later frame), %d icons loaded, %d interface elements searched. "
            "Scans and reads now run %d times less often until drawing is under %.0f ms again.",
            totalMs, kSlowFrameMs, m_SlowRun, kSectionNames[slowest], m_SectionMs[slowest],
            m_Frame.drawnGrids, m_Frame.drawnItems, static_cast<int>(m_GroundTags.size()),
            m_LastGroundScan.frame == m_FrameIndex ? "in this frame" : "in an earlier frame",
            m_LastGroundScan.items, m_LastGroundScan.resolved, m_LastGroundScan.waiting,
            m_Frame.nameReads, m_Frame.rarityReads, m_Frame.priceLookups,
            m_Frame.pendingItems, m_Frame.textureLoads, m_Frame.uiNodes, kGuardIntervalFactor, kSlowFrameMs);
        ctx()->Log.Warn(line);
    }

    // Where a delay of the prices comes from. All numbers are DrawUI's (render thread); the cost of the
    // host's scan on its worker thread is in the program's Debug -> DataVis -> "Inventory Scan".
    void DrawPerfSection() {
        ImGui::Spacing();
        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "%s", I18n::Tr("debug_perf_title"));

        // The setting most likely to change the delay a player sees: when lowering it helps while the
        // timings below stay low, the interval was the delay, not the read.
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14.0f);
        ImGui::SliderInt(I18n::TrId("debug_scan_interval"), &m_PerfScanIntervalMs, 50, 2000, "%d",
                         ImGuiSliderFlags_AlwaysClamp);
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("debug_scan_interval_hint"));

        // One row per timing: a fixed-fit table without Resizable fits the translated labels every frame.
        auto row = [](const char* label, double last, double peak, double warn, double bad) {
            ImVec4 c = (peak > bad) ? ImVec4(1.0f, 0.35f, 0.35f, 1.0f)
                     : (peak > warn) ? ImVec4(1.0f, 0.85f, 0.2f, 1.0f)
                     : ImVec4(0.5f, 0.9f, 0.5f, 1.0f);
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(label);
            ImGui::TableNextColumn();
            const std::string timing = I18n::TrF("debug_perf_timing",
                { { "last", Num("%.3f", last) }, { "peak", Num("%.3f", peak) } });
            ImGui::TextColored(c, "%s", timing.c_str());
        };

        ImGui::Spacing();
        ImGui::Indent();
        if (ImGui::BeginTable("##perf", 2, ImGuiTableFlags_SizingFixedFit)) {
            row(I18n::Tr("debug_perf_scan"),           m_PerfScanCallMs, m_PerfPeakScanCallMs, 0.5, 2.0);
            row(I18n::Tr("debug_perf_get_all"),        m_PerfGetAllMs,   m_PerfPeakGetAllMs,   1.0, 5.0);
            row(I18n::Tr("debug_perf_draw_inventory"), m_PerfDrawInvMs,  m_PerfPeakDrawInvMs,  1.0, 4.0);
            row(I18n::Tr("debug_perf_draw_ground"),    m_PerfGroundMs,   m_PerfPeakGroundMs,   1.0, 4.0);
            row(I18n::Tr("debug_perf_lookup"),         m_PerfLookupMs,   m_PerfPeakLookupMs,   0.5, 3.0);
            ImGui::EndTable();
        }

        ImGui::Spacing();
        Show(I18n::TrF("debug_lookup_counts",
            { { "found", Num("%d", m_PerfLookupExact) }, { "missed", Num("%d", m_PerfLookupMiss) } }));
        Show(I18n::TrF("debug_cached_counts",
            { { "inventories", Num("%d", m_PerfCachedInvCount) }, { "items", Num("%d", m_PerfCachedItemCount) } }));
        ImGui::Unindent();

        if (ImGui::Button(I18n::TrId("debug_reset_peaks"))) {
            m_PerfPeakScanCallMs = m_PerfPeakGetAllMs = m_PerfPeakDrawInvMs = 0.0;
            m_PerfPeakGroundMs = m_PerfPeakLookupMs = 0.0;
        }
        ImGui::SameLine();
        ImGui::TextDisabled("%s", I18n::Tr("debug_worker_cost_hint"));

        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
    }

    // What the Debug tab shows of the game, copied at most twice a second (counted from the end of the last
    // copy): the inventories come with every carried stash item and its names.
    struct DebugCopy {
        bool taken = false;
        std::chrono::steady_clock::time_point takenAt{}, drawnAt{};
        PluginSDK::Snapshot snapshot;   // the entities of type Item only
        std::vector<PluginSDK::Inventory> inventories;
    };

    void RefreshDebugCopy() {
        m_Debug.drawnAt = std::chrono::steady_clock::now();
        if (m_Debug.taken && m_Debug.drawnAt - m_Debug.takenAt < std::chrono::milliseconds(kDebugCopyMs)) return;
        m_Debug.snapshot = ctx()->Game.GetSnapshot(PluginSDK::EntityType::Item);
        m_Debug.inventories = ctx()->Inventory.GetAll();
        m_Debug.taken = true;
        m_Debug.takenAt = std::chrono::steady_clock::now();
    }

    void DrawDebugPanel() {
        RefreshDebugCopy();
        const PluginSDK::Snapshot& snap = m_Debug.snapshot;
        m_Frame = FrameStats{};   // the tab prices its items within a budget of its own; DrawUI starts anew

        using NinjaPricerText::YesNo;
        const ImVec4 heading(0.6f, 0.8f, 1.0f, 1.0f);
        auto st = ctx()->Prices.GetStatus();
        ImGui::TextColored(heading, "%s", I18n::Tr("debug_price_service"));
        ImGui::Indent();
        Show(I18n::TrF("debug_loaded", { { "value", YesNo(st.loaded) } }));
        Show(I18n::TrF("debug_total_items", { { "count", Num("%d", st.totalItems) } }));
        ImGui::Text("DivineInChaos: %.2f", st.divineInChaos);     // SDK field names
        ImGui::Text("ExaltedInChaos: %.2f", st.exaltedInChaos);
        Show(I18n::TrF("debug_categories", { { "ok", Num("%d", st.catsOk) },
            { "pending", Num("%d", st.catsPending) }, { "failed", Num("%d", st.catsFailed) } }));
        ImGui::Unindent();

        DrawPerfSection();

        ImGui::Separator();

        ImGui::TextColored(heading, "%s", I18n::Tr("debug_game_state"));
        ImGui::Indent();
        Show(I18n::TrF("debug_attached", { { "value", YesNo(snap.IsAttached) } }));
        Show(I18n::TrF("debug_state", { { "state", Num("%d", static_cast<int>(snap.State)) } }));
        Show(I18n::TrF("debug_area", { { "area", snap.CurrentAreaName },
            { "level", Num("%d", snap.CurrentAreaLevel) } }));
        Show(I18n::TrF("debug_hideout_town", { { "hideout", YesNo(snap.IsHideout) },
            { "town", YesNo(snap.IsTown) } }));
        ImGui::Unindent();

        ImGui::Separator();

        ImGui::TextColored(heading, "%s", I18n::Tr("debug_ground_items"));
        int worldItems = 0;
        for (const auto& e : snap.Entities) {
            if (e.EntitySubtype == PluginSDK::EntitySubtype::WorldItem) worldItems++;
        }
        ImGui::Indent();
        Show(I18n::TrF("debug_world_items", { { "count", Num("%d", worldItems) } }));
        Show(I18n::TrF("debug_name_cache", { { "count", Num("%d", static_cast<int>(m_NameCache.size())) } }));
        ImGui::Unindent();

        if (worldItems > 0 && ImGui::TreeNode(I18n::TrId("debug_world_item_details"))) {
            int count = 0;
            for (const auto& e : snap.Entities) {
                if (e.EntitySubtype != PluginSDK::EntitySubtype::WorldItem) continue;
                if (count++ >= 5) break;

                const std::string name = GetGroundLookupName(e);
                const PluginSDK::PriceResult price =
                    name.empty() ? PluginSDK::PriceResult{} : CachedItemMemo(e.Address, name).quote.price;

                ImGui::Indent();
                ImGui::Text("ID:%u Addr:0x%llX Valid:%d",
                    e.Id, (unsigned long long)e.Address, (int)e.IsValid);
                ImGui::Indent();
                Show(I18n::TrF("debug_item_name", { { "name",
                    name.empty() ? std::string(I18n::Tr("debug_not_read_yet")) : name } }));
                Show(I18n::TrF("debug_item_position", { { "x", Num("%.0f", e.WorldX) },
                    { "y", Num("%.0f", e.WorldY) }, { "z", Num("%.0f", e.WorldZ) },
                    { "zone", Num("%d", static_cast<int>(e.Zone)) } }));
                float sx, sy;
                bool vis = ctx()->Render.WorldToScreen(e.WorldX, e.WorldY, e.WorldZ, sx, sy);
                Show(I18n::TrF("debug_item_screen", { { "x", Num("%.0f", sx) }, { "y", Num("%.0f", sy) },
                    { "visible", YesNo(vis) } }));
                Show(I18n::TrF("debug_price_found", { { "value", YesNo(price.found) } }));
                if (price.found) {
                    ImGui::SameLine();
                    Show("-> " + FormatPriceLocal(GetDisplayValue(price, m_DisplayCurrency), m_DisplayCurrency));
                }
                ImGui::Unindent();
                ImGui::Unindent();
                ImGui::Spacing();
            }
            ImGui::TreePop();
        }

        ImGui::Separator();

        const std::vector<PluginSDK::Inventory>& invs = m_Debug.inventories;
        ImGui::TextColored(heading, "%s", I18n::Tr("debug_inventory_data"));
        ImGui::Indent();
        Show(I18n::TrF("debug_inventories_available", { { "count", Num("%d", static_cast<int>(invs.size())) } }));
        ImGui::Unindent();

        for (const auto& inv : invs) {
            const char* invName = ctx()->Inventory.GetName(inv.InventoryId);
            if (!invName) invName = I18n::Tr("debug_unknown_inventory");

            const std::string node = I18n::TrF("debug_inventory_node", {
                { "id", Num("%d", inv.InventoryId) }, { "name", invName },
                { "width", Num("%d", inv.TotalBoxesX) }, { "height", Num("%d", inv.TotalBoxesY) },
                { "count", Num("%d", static_cast<int>(inv.Items.size())) } });
            if (ImGui::TreeNode((void*)(intptr_t)inv.InventoryId, "%s", node.c_str()))
            {
                ImGui::Indent();
                Show(I18n::TrF("debug_grid", { { "valid", YesNo(inv.Grid.Valid) },
                    { "x", Num("%.0f", inv.Grid.GridScreenX) }, { "y", Num("%.0f", inv.Grid.GridScreenY) },
                    { "cell", Num("%.1f", inv.Grid.CellSize) } }));

                // Priced as the overlay prices them and into the same memo: an item over the frame's budget
                // counts once a later frame has priced it.
                int matchCount = 0;
                for (const auto& item : inv.Items) {
                    const ItemMemo* memo = DrawnItemPrice(item, GetItemLookupName(item));
                    if (memo && memo->quote.price.found) matchCount++;
                }
                Show(I18n::TrF("debug_price_matches", { { "matched", Num("%d", matchCount) },
                    { "total", Num("%d", static_cast<int>(inv.Items.size())) } }));
                ImGui::Unindent();

                if (ImGui::TreeNode(I18n::TrId("debug_item_list"))) {
                    int count = 0;
                    for (const auto& item : inv.Items) {
                        if (count++ >= 10) break;
                        const std::string dn = GetItemLookupName(item);
                        const ItemMemo* memo = DrawnItemPrice(item, dn);

                        ImGui::Indent();
                        Show(I18n::TrF("debug_item_row", { { "x", Num("%d", item.SlotX) },
                            { "y", Num("%d", item.SlotY) }, { "name", dn },
                            { "stack", Num("%d", item.StackCount) }, { "path", item.Path } }));
                        ImGui::Indent();
                        Show(I18n::TrF("debug_item_price", { { "price", !memo
                            ? std::string(I18n::Tr("debug_not_read_yet")) : memo->quote.price.found
                            ? FormatPriceLocal(GetDisplayValue(memo->quote.price, m_DisplayCurrency), m_DisplayCurrency)
                            : std::string(I18n::Tr("debug_not_found")) } }));
                        ImGui::Unindent();
                        ImGui::Unindent();
                    }
                    ImGui::TreePop();
                }
                ImGui::TreePop();
            }
        }

        ImGui::Separator();

        ImGui::TextColored(heading, "%s", I18n::Tr("debug_rendering"));
        ImGui::Indent();
        ImGui::Text("IsOverlayMode: %s", YesNo(ctx()->Game.IsOverlayMode()));   // the SDK call's name
        Show(I18n::TrF("debug_screen_size", { { "width", Num("%d", snap.ScreenWidth) },
            { "height", Num("%d", snap.ScreenHeight) } }));
        ImGui::Unindent();
    }

    // What is known of one item on the ground, per entity address, so that a scan reads only newly dropped
    // items: the name, rarity, stack and price. What depends on the display currency is computed with the
    // tags (RebuildGroundTags). Cleared on an area change; a price flush keeps everything but the price
    // (InvalidatePrices). `epoch` marks the scan that saw the item last (for eviction).
    struct GroundResolve {
        uint32_t entityId = 0;
        float wx = 0, wy = 0, wz = 0;
        std::string name;                  // "" until read
        int nameFailures = 0;              // reads that found no name (GroundNameRetryDelay)
        std::chrono::steady_clock::time_point nameRetryAt{};
        int rarity = -1;                   // -1: not read
        bool stackRead = false;
        bool stackMissing = false;         // seen without a stack once (ReadGroundInner)
        int stackMultiplier = 1;
        bool priced = false;               // priced since the last price flush
        bool priceable = false;            // ... and drawn
        int readFailures = 0;              // scans that could not read all of it
        std::chrono::steady_clock::time_point readRetryAt = kNever;   // priced, but not all read: again then
        std::string identityName;          // the English name the currency rule compares
        PluginSDK::PriceResult price{};
        std::chrono::steady_clock::time_point iconRetryAt{};   // IconDue
        uint32_t epoch = 0;
    };
    struct GroundWork { bool again; float distSq; uintptr_t address; };   // again: priced, only read again

    // Reads the items on the ground and prices them (game reads per item), so it runs on the scan interval,
    // not on every frame. A dense map holds thousands of entities and a loot explosion hundreds of new
    // items, therefore:
    // - the snapshot is the Item-filtered one: the SDK skips every other entity before its strings are
    //   copied (unfiltered, about 10 us per entity: 55-85 ms at 6000+);
    // - new items are resolved nearest first within kGroundResolvesPerScan and kGroundResolveBudgetMs, the
    //   rest on the next scans; a priced item that is read again takes only what the new items leave of
    //   that budget;
    // - an item whose name does not come is tried again with a growing pause (GroundNameRetryDelay).
    void ScanGroundItems() {
        PluginSDK::Snapshot snap = ctx()->Game.GetSnapshot(PluginSDK::EntityType::Item);
        const uint32_t epoch = ++m_GroundScanEpoch;
        const auto now = std::chrono::steady_clock::now();
        const float px = snap.Player.WorldX, py = snap.Player.WorldY;

        m_GroundWork.clear();
        for (const auto& e : snap.Entities) {
            if (e.EntityType != PluginSDK::EntityType::Item || !e.Address) continue;
            ++m_Frame.groundItems;
            auto [cit, added] = m_GroundResolveCache.try_emplace(e.Address);
            GroundResolve& r = cit->second;
            if (added || r.entityId != e.Id) {
                // A new item, or another entity at a freed address. An item does not change while it lies
                // on the ground, so what was read of it is kept until it is picked up.
                r = GroundResolve{};
                r.entityId = e.Id;
                r.wx = e.WorldX; r.wy = e.WorldY; r.wz = e.WorldZ;
            }
            r.epoch = epoch;
            if (r.priced && now < r.readRetryAt) {
                // A price found before its icon was on disk asks for the icon again (no game read).
                if (m_ShowItemIcons && r.priceable && IconDue(r.price, r.iconRetryAt) && TakeIconRetry())
                    RetryIcon(r.price, r.identityName, r.iconRetryAt);
                continue;
            }
            if (r.name.empty() && now < r.nameRetryAt) continue;
            const float dx = r.wx - px, dy = r.wy - py;
            m_GroundWork.push_back({ r.priced, dx * dx + dy * dy, e.Address });
        }

        // Items without a price before those only read again, and each nearest first: within the budget the
        // items next to the player are priced first.
        std::sort(m_GroundWork.begin(), m_GroundWork.end(), [](const GroundWork& a, const GroundWork& b) {
            return a.again != b.again ? b.again : a.distSq < b.distSq;
        });
        const double t0 = PerfNowMs();
        for (size_t i = 0; i < m_GroundWork.size(); ++i) {
            if (m_Frame.groundResolved >= kGroundResolvesPerScan ||
                (m_Frame.groundResolved > 0 && PerfNowMs() - t0 >= kGroundResolveBudgetMs)) {
                m_Frame.groundWaiting = static_cast<int>(m_GroundWork.size() - i);
                break;
            }
            const uintptr_t address = m_GroundWork[i].address;
            ResolveGroundItem(address, m_GroundResolveCache[address], now);
            ++m_Frame.groundResolved;
        }

        // The items no longer on the ground (picked up, despawned).
        for (auto it = m_GroundResolveCache.begin(); it != m_GroundResolveCache.end(); ) {
            if (it->second.epoch != epoch) it = m_GroundResolveCache.erase(it);
            else ++it;
        }
        RebuildGroundTags();
        m_LastGroundScan = { m_FrameIndex, m_Frame.groundItems, m_Frame.groundResolved, m_Frame.groundWaiting };
    }

    // The pause before an item on the ground whose name could not be read is tried again: the next scan
    // after the first miss (a name still loading right after the drop), then 125 ms doubling to
    // kGroundNameRetryMaxMs.
    static std::chrono::milliseconds GroundNameRetryDelay(int failures) {
        if (failures <= 1) return std::chrono::milliseconds(0);
        const int shift = (std::min)(failures - 2, 8);
        return std::chrono::milliseconds((std::min)(125 << shift, kGroundNameRetryMaxMs));
    }

    // One item on the ground: its name (once), its price (again after a price flush), and once each its
    // rarity, for a price in a unique category, and its stack size. What could not be read (an item caught
    // while the game still builds it) is read again on later scans with the pauses of GroundNameRetryDelay,
    // at most kGroundReadRetries times.
    void ResolveGroundItem(uintptr_t address, GroundResolve& r, std::chrono::steady_clock::time_point now) {
        if (r.name.empty()) {
            r.name = GroundLookupName(r.entityId, address);
            if (r.name.empty()) {
                ++r.nameFailures;
                r.nameRetryAt = now + GroundNameRetryDelay(r.nameFailures);
                return;
            }
        }
        const ItemMemo& memo = TimedItemLookup(address, r.name);
        const PluginSDK::PriceResult& price = memo.quote.price;
        // Unique-category guard: a name can be priced as a unique that merely contains it (the base type
        // "Heavy Belt" as "Headhunter"), so such a price needs an item of rarity 3 (unique).
        const bool unique = price.found && IsUniqueCategory(price.category);
        bool read = memo.identityKnown;
        if (price.found && !ReadGroundInner(address, r, unique)) read = false;

        r.priced = true;
        r.readRetryAt = kNever;
        if (!read) {
            if (++r.readFailures <= kGroundReadRetries) r.readRetryAt = now + GroundNameRetryDelay(r.readFailures);
            else r.stackMissing = true;   // no stack size to be had: priced as one item
        }
        // Not drawn before the stack size is known: a price of 1 for a stack of 10 would be wrong.
        r.priceable = price.found && (r.stackRead || r.stackMissing) && (!unique || r.rarity == 3);
        if (!r.priceable) return;
        r.identityName = memo.quote.IdentityName(r.name);   // the currency rule compares the English name
        r.price = price;
        r.iconRetryAt = m_FrameNow + kIconRetryInterval;
    }

    // What a price needs of the item inside the container on the ground: its stack size and, for a price in
    // a unique category, its rarity. False when something of it could not be read. An item whose rarity
    // keeps that price off the screen needs no stack size: it is read when a price update moves the item
    // out of the unique categories.
    bool ReadGroundInner(uintptr_t address, GroundResolve& r, bool unique) {
        const auto neverDrawn = [&] { return unique && r.rarity >= 0 && r.rarity != 3; };
        const bool needsRarity = unique && r.rarity < 0;
        if (neverDrawn() || (!needsRarity && r.stackRead)) return true;
        const auto inner = ctx()->Entities.GetWorldItemInner(address);
        if (!inner) return false;
        if (needsRarity && inner->Components.HasMods()) {
            const auto mods = ctx()->Components.ReadMods(inner->Components.Mods);
            ++m_Frame.rarityReads;
            if (mods.Valid) r.rarity = mods.Rarity;
            if (neverDrawn()) return true;
        }
        if (!r.stackRead) {
            if (inner->Components.HasStack()) {
                const int count = ctx()->Components.GetStackCount(inner->Components.Stack);
                if (count > 0) {
                    r.stackRead = true;
                    r.stackMultiplier = count;
                }
            } else if (r.stackMissing) {
                r.stackRead = true;   // twice without one: gear, which never stacks
            } else {
                r.stackMissing = true;
            }
        }
        return r.stackRead && (!unique || r.rarity >= 0);
    }

    // The tags of the items the last scan saw, from what is known of them: no game read, so another display
    // currency or the icon switch applies without a scan.
    void RebuildGroundTags() {
        m_GroundTagsDirty = false;
        m_GroundTags.clear();
        for (const auto& entry : m_GroundResolveCache) {
            const GroundResolve& gr = entry.second;
            if (gr.epoch != m_GroundScanEpoch || !gr.priceable) continue;
            float displayValue = GetDisplayValue(gr.price, m_DisplayCurrency) * gr.stackMultiplier;
            if (!ShouldShowPrice(gr.identityName, displayValue)) continue;

            GroundTag t;
            t.wx = gr.wx; t.wy = gr.wy; t.wz = gr.wz;
            t.displayValue = displayValue;
            t.chaos = gr.price.chaos * gr.stackMultiplier;
            t.iconPath = m_ShowItemIcons ? gr.price.iconPath : std::string();
            m_GroundTags.push_back(std::move(t));
        }
    }

    // Prices draw over the game, but behind the program's menu while it is open: the background list lies
    // under every ImGui window.
    ImDrawList* OverlayDrawList() {
        return ctx()->Game.IsMenuVisible() ? ImGui::GetBackgroundDrawList()
                                           : ImGui::GetForegroundDrawList();
    }

    // On every frame: the camera moves, so the screen positions do too. No game read.
    void DrawGroundTags() {
        if (m_GroundTags.empty()) return;
        ImDrawList* dl = OverlayDrawList();
        float baseFontSize = ImGui::GetFontSize() * m_TextScale;
        if (ImGui::GetFontSize() <= 0.f) return;

        for (const auto& t : m_GroundTags) {
            float sx, sy;
            if (!ctx()->Render.WorldToScreen(t.wx, t.wy, t.wz, sx, sy))
                continue;

            PriceTag tag = MeasurePriceTag(t.displayValue, baseFontSize, t.iconPath);

            // The anchor is a point: a box of size 0.
            float blockX, blockY;
            CalcGroundPricePos(sx, sy, /*labelW=*/0.0f, /*labelH=*/0.0f,
                               tag.totalW, tag.totalH, baseFontSize, blockX, blockY);

            DrawPriceTag(dl, baseFontSize, blockX, blockY, tag, t.chaos);
        }
    }

    // Whether DrawInventoryOverlays prices this inventory under the current settings. The host sets
    // Grid.Valid only while the inventory's panel is open, so no panel is looked for here, whatever the
    // language or the layout. DrawUI's scan cadence latch asks the same question: a grid the overlay never
    // draws (the flask belt on the HUD) must not hold the fast cadence.
    bool IsDrawnInventory(const PluginSDK::Inventory& inv) const {
        if (!inv.Grid.Valid || inv.Grid.CellSize < 1.0f) return false;
        if (inv.InventoryId == kRitualShopInventoryId) return m_ShowRitualPrices;
        if (inv.InventoryId == kNpcShopInventoryId) return m_ShowNpcShopPrices;
        if (inv.InventoryId == kItemContainerInventoryId) return m_ShowItemContainerPrices;
        if (inv.InventoryId == 1) return m_ShowInventoryPrices;
        return m_ShowOtherInventoryPrices && !IsEquippedInventoryId(inv.InventoryId);
    }

    // Drawn every frame for every item of the grid: no game read in a steady frame. The name comes from the
    // host's snapshot, the price and the rarity from the item memo; an item the memo does not hold yet (a
    // new item, or after a price flush) is priced within the frame's budget, and the rest wait for the next
    // frames.
    void DrawInventoryGrid(const PluginSDK::Inventory& inv) {
        ImDrawList* dl = OverlayDrawList();
        float baseFontSize = ImGui::GetFontSize() * m_TextScale;
        ++m_Frame.drawnGrids;
        m_Frame.drawnItems += static_cast<int>(inv.Items.size());

        for (const auto& item : inv.Items) {
            const std::string& displayName = GetItemLookupName(item);
            if (displayName.empty()) continue;

            const ItemMemo* memo = DrawnItemPrice(item, displayName);
            if (!memo) continue;   // priced on a later frame (TakeResolveBudget)
            const ItemQuote& quote = memo->quote;
            const PluginSDK::PriceResult& price = quote.price;
            if (price.found) ++m_PerfLookupExact; else ++m_PerfLookupMiss;
            if (!price.found) continue;

            // Unique-category guard (see ResolveGroundItem): the rarity is read once, when the item is
            // priced.
            if (IsUniqueCategory(price.category) && item.Address && memo->rarity != 3)
                continue;

            int multiplier = (item.StackCount > 1) ? item.StackCount : 1;
            float displayValue = GetDisplayValue(price, m_DisplayCurrency) * multiplier;
            if (!ShouldShowPrice(quote.IdentityName(displayName), displayValue)) continue;

            // Special stash tabs (currency, fragments, expedition, ...) place their cells freely, not on a
            // uniform grid: the host gives each item's own screen rectangle. Regular tabs and the backpack
            // are computed from the grid.
            float cellX, cellY, cellW, cellH;
            if (item.ScreenValid) {
                cellX = item.ScreenX;
                cellY = item.ScreenY;
                cellW = item.ScreenW;
                cellH = item.ScreenH;
            } else {
                cellX = inv.Grid.GridScreenX + item.SlotX * inv.Grid.CellSize;
                cellY = inv.Grid.GridScreenY + item.SlotY * inv.Grid.CellSize;
                cellW = item.Width * inv.Grid.CellSize;
                cellH = item.Height * inv.Grid.CellSize;
            }

            float fontSize = ComputeAdaptiveFontSize(baseFontSize, cellW, cellH);

            PriceTag tag = MeasurePriceTag(displayValue, fontSize,
                m_ShowItemIcons ? price.iconPath : std::string(), cellW - 4.0f);

            float labelX, labelY;
            CalcUiPricePos(cellX, cellY, cellW, cellH, tag.totalW, tag.totalH, 2.0f, labelX, labelY);

            DrawPriceTag(dl, fontSize, labelX, labelY, tag, price.chaos * multiplier);
        }
    }

    void DrawInventoryOverlays() {
        for (const auto& inv : m_CachedInventories) {
            if (IsDrawnInventory(inv)) DrawInventoryGrid(inv);
        }
    }

    struct CurrencyTex {
        ImTextureID id = ImTextureID{};
        ID3D11ShaderResourceView* srv = nullptr;
        int w = 0;
        int h = 0;
        bool valid = false;
    };

    // A measured price label: plain text, or the value and the currency icon. totalW / totalH bound the
    // whole block: callers anchor it by them.
    struct PriceTag {
        std::string text;
        float textW = 0.0f, textH = 0.0f;
        const CurrencyTex* tex = nullptr;   // null => render text only
        float iconW = 0.0f, iconH = 0.0f, gap = 0.0f;
        float totalW = 0.0f, totalH = 0.0f;
        const CurrencyTex* itemTex = nullptr;   // item icon (left of everything); null => none
        float itemIconW = 0.0f, itemIconH = 0.0f, itemGap = 0.0f;
    };

    static constexpr float kIconHeightMul = 1.4f;   // icon height vs text line height

    void LoadCurrencyTexture(int idx) {
        if (idx < 0 || idx > 2) return;
        auto* device = static_cast<ID3D11Device*>(ctx()->D3DDevice);
        if (!device) return;

        // By DisplayCurrency. The host names its icons by display name since desktop 356; an older host's
        // code-named file is the fallback (an install keeps both after an update).
        static const wchar_t* kFiles[3]    = { L"Divine Orb.png", L"Exalted Orb.png", L"Chaos Orb.png" };
        static const wchar_t* kOldFiles[3] = { L"divine.png", L"exalted.png", L"chaos.png" };

        // Resources lie next to the host's executable. An absolute wide path: the install directory may be
        // non-ASCII.
        wchar_t exePath[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return;
        const std::filesystem::path folder = std::filesystem::path(exePath).parent_path()
            / L"Resources" / L"currency" / L"poe2";

        std::ifstream f(folder / kFiles[idx], std::ios::binary);
        if (!f.is_open()) f.open(folder / kOldFiles[idx], std::ios::binary);
        if (!f.is_open()) return;
        std::vector<unsigned char> bytes(
            (std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (bytes.empty()) return;

        int w = 0, h = 0;
        unsigned char* data = stbi_load_from_memory(
            bytes.data(), static_cast<int>(bytes.size()), &w, &h, nullptr, 4);
        if (!data) return;

        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = static_cast<UINT>(w);
        desc.Height = static_cast<UINT>(h);
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

        D3D11_SUBRESOURCE_DATA init = {};
        init.pSysMem = data;
        init.SysMemPitch = static_cast<UINT>(w * 4);

        ID3D11Texture2D* tex = nullptr;
        HRESULT hr = device->CreateTexture2D(&desc, &init, &tex);
        stbi_image_free(data);
        if (FAILED(hr) || !tex) return;

        ID3D11ShaderResourceView* srv = nullptr;
        D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
        srvDesc.Format = desc.Format;
        srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvDesc.Texture2D.MipLevels = 1;
        hr = device->CreateShaderResourceView(tex, &srvDesc, &srv);
        tex->Release();
        if (FAILED(hr) || !srv) return;

        m_CurrencyTex[idx].srv   = srv;
        m_CurrencyTex[idx].id    = reinterpret_cast<ImTextureID>(srv);
        m_CurrencyTex[idx].w     = w;
        m_CurrencyTex[idx].h     = h;
        m_CurrencyTex[idx].valid = true;
    }

    const CurrencyTex* GetCurrencyTexture(DisplayCurrency c) {
        int idx = static_cast<int>(c);
        if (idx < 0 || idx > 2) return nullptr;
        if (!m_CurrencyTexTried[idx]) {
            m_CurrencyTexTried[idx] = true;   // try once; don't retry every frame
            LoadCurrencyTexture(idx);
        }
        return m_CurrencyTex[idx].valid ? &m_CurrencyTex[idx] : nullptr;
    }

    void ReleaseCurrencyTextures() {
        for (int i = 0; i < 3; i++) {
            if (m_CurrencyTex[i].srv) m_CurrencyTex[i].srv->Release();
            m_CurrencyTex[i] = CurrencyTex{};
            m_CurrencyTexTried[i] = false;
        }
        for (auto& kv : m_ItemTex) if (kv.second.srv) kv.second.srv->Release();
        m_ItemTex.clear();
    }

    // Item icons loaded from the host's PNG cache, by path.
    std::unordered_map<std::string, CurrencyTex> m_ItemTex;   // key = absolute UTF-8 path

    // A new icon is read from disk, decoded and uploaded on the render thread: at most
    // kTextureLoadsPerFrame a frame. An icon over the cap is drawn without until a later frame loads it.
    const CurrencyTex* GetItemTexture(const std::string& path) {
        if (path.empty()) return nullptr;
        auto it = m_ItemTex.find(path);
        if (it != m_ItemTex.end()) return it->second.valid ? &it->second : nullptr;
        if (m_Frame.textureLoads >= kTextureLoadsPerFrame) return nullptr;
        ++m_Frame.textureLoads;
        CurrencyTex t{};   // default-invalid; inserted even on failure so we don't retry every frame
        auto* device = static_cast<ID3D11Device*>(ctx()->D3DDevice);
        if (device) {
            // UTF-8 path -> wide for Unicode-safe open (install dir may be non-ASCII).
            int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
            std::wstring wp(wn > 0 ? wn - 1 : 0, L'\0');
            if (wn > 0) MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wp.data(), wn);
            std::ifstream f(wp, std::ios::binary);
            if (f.is_open()) {
                std::vector<unsigned char> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                int w = 0, h = 0;
                unsigned char* data = bytes.empty() ? nullptr
                    : stbi_load_from_memory(bytes.data(), (int)bytes.size(), &w, &h, nullptr, 4);
                if (data) {
                    D3D11_TEXTURE2D_DESC desc = {};
                    desc.Width=(UINT)w; desc.Height=(UINT)h; desc.MipLevels=1; desc.ArraySize=1;
                    desc.Format=DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count=1;
                    desc.Usage=D3D11_USAGE_DEFAULT; desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA init = {}; init.pSysMem=data; init.SysMemPitch=(UINT)(w*4);
                    ID3D11Texture2D* tex=nullptr;
                    if (SUCCEEDED(device->CreateTexture2D(&desc,&init,&tex)) && tex) {
                        ID3D11ShaderResourceView* srv=nullptr;
                        D3D11_SHADER_RESOURCE_VIEW_DESC sd={}; sd.Format=desc.Format;
                        sd.ViewDimension=D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels=1;
                        if (SUCCEEDED(device->CreateShaderResourceView(tex,&sd,&srv)) && srv) {
                            t.srv=srv; t.id=reinterpret_cast<ImTextureID>(srv); t.w=w; t.h=h; t.valid=true;
                        }
                        tex->Release();
                    }
                    stbi_image_free(data);
                }
            }
        }
        auto& slot = m_ItemTex.emplace(path, t).first->second;
        return slot.valid ? &slot : nullptr;
    }

    // Measures a price label at this font size in the chosen style; text when the icon texture is missing.
    // iconPath: an item icon in front of the label. maxWidth: when > 0, the item icon is left out where it
    // would exceed this width.
    PriceTag MeasurePriceTag(float displayValue, float fontSize,
                             const std::string& iconPath = "", float maxWidth = 0.0f) {
        PriceTag tag;
        float ref = ImGui::GetFontSize();
        float scale = (ref > 0.0f) ? (fontSize / ref) : 1.0f;

        const CurrencyTex* tex = (m_PriceDisplayStyle == PriceDisplayStyle::Image)
            ? GetCurrencyTexture(m_DisplayCurrency) : nullptr;

        if (tex) {
            tag.text = FormatPriceNumberLocal(displayValue);
            ImVec2 ts = ImGui::CalcTextSize(tag.text.c_str());
            tag.textW = ts.x * scale;
            tag.textH = ts.y * scale;
            tag.tex   = tex;
            tag.iconH = tag.textH * kIconHeightMul;
            float aspect = (tex->h > 0) ? (static_cast<float>(tex->w) / tex->h) : 1.0f;
            tag.iconW = tag.iconH * aspect;
            tag.gap   = fontSize * 0.15f;
            tag.totalW = tag.textW + tag.gap + tag.iconW;
            tag.totalH = tag.iconH;   // icon is the taller element
        } else {
            tag.text = FormatPriceLocal(displayValue, m_DisplayCurrency);
            ImVec2 ts = ImGui::CalcTextSize(tag.text.c_str());
            tag.textW = ts.x * scale;
            tag.textH = ts.y * scale;
            tag.totalW = tag.textW;
            tag.totalH = tag.textH;
        }

        if (!iconPath.empty()) {
            const CurrencyTex* itex = GetItemTexture(iconPath);
            if (itex) {
                float ih = tag.totalH;
                float aspect = (itex->h > 0) ? ((float)itex->w / itex->h) : 1.0f;
                float iw = ih * aspect;
                float ig = fontSize * 0.15f;
                float candidate = iw + ig + tag.totalW;
                if (maxWidth <= 0.0f || candidate <= maxWidth) {
                    tag.itemTex = itex; tag.itemIconW = iw; tag.itemIconH = ih; tag.itemGap = ig;
                    tag.totalW = candidate;
                }
            }
        }

        return tag;
    }

    void DrawPriceTag(ImDrawList* dl, float fontSize, float x, float y,
        const PriceTag& tag, float chaosValue)
    {
        float pad = 2.0f;
        dl->AddRectFilled(ImVec2(x - pad, y - pad),
            ImVec2(x + tag.totalW + pad, y + tag.totalH + pad),
            IM_COL32(0, 0, 0, 200), 2.0f);

        float cursorX = x;
        if (tag.itemTex) {
            float iy = y + (tag.totalH - tag.itemIconH) * 0.5f;
            dl->AddImage(tag.itemTex->id, ImVec2(cursorX, iy),
                ImVec2(cursorX + tag.itemIconW, iy + tag.itemIconH));
            cursorX += tag.itemIconW + tag.itemGap;
        }

        ImU32 col = GetPriceColorLocal(chaosValue, m_CachedDivineInChaos);
        if (tag.tex) {
            float textY = y + (tag.totalH - tag.textH) * 0.5f;
            dl->AddText(ImGui::GetFont(), fontSize, ImVec2(cursorX, textY), col, tag.text.c_str());
            float iconX = cursorX + tag.textW + tag.gap;
            float iconY = y + (tag.totalH - tag.iconH) * 0.5f;
            dl->AddImage(tag.tex->id, ImVec2(iconX, iconY),
                ImVec2(iconX + tag.iconW, iconY + tag.iconH));
        } else {
            float textY = tag.itemTex ? (y + (tag.totalH - tag.textH) * 0.5f) : y;
            dl->AddText(ImGui::GetFont(), fontSize, ImVec2(cursorX, textY), col, tag.text.c_str());
        }
    }

    float ComputeAdaptiveFontSize(float baseFontSize, float cellW, float cellH) {
        float minDim = (cellW < cellH) ? cellW : cellH;
        float maxTextH = minDim * 0.35f;
        if (baseFontSize > maxTextH && maxTextH > 6.0f)
            return maxTextH;
        return baseFontSize;
    }

    void CalcUiPricePos(float cellX, float cellY, float cellW, float cellH,
        float textW, float textH, float pad, float& outX, float& outY)
    {
        switch (m_UiPricePosition) {
        case UiPricePosition::TopLeft:
            outX = cellX + pad;
            outY = cellY + pad;
            break;
        case UiPricePosition::TopRight:
            outX = cellX + cellW - textW - pad;
            outY = cellY + pad;
            break;
        case UiPricePosition::BottomLeft:
            outX = cellX + pad;
            outY = cellY + cellH - textH - pad;
            break;
        case UiPricePosition::BottomRight:
        default:
            outX = cellX + cellW - textW - pad;
            outY = cellY + cellH - textH - pad;
            break;
        }
    }

    void CalcGroundPricePos(float labelX, float labelY, float labelW, float labelH,
        float textW, float textH, float fontSize, float& outX, float& outY)
    {
        float cx = labelX + labelW * 0.5f;
        switch (m_GroundPricePosition) {
        case GroundPricePosition::Top:
        default:
            outX = cx - textW * 0.5f;
            outY = labelY - fontSize - 4.0f;
            break;
        case GroundPricePosition::Bottom:
            outX = cx - textW * 0.5f;
            outY = labelY + labelH + 4.0f;
            break;
        case GroundPricePosition::Left:
            outX = labelX - textW - 6.0f;
            outY = labelY + (labelH - textH) * 0.5f;
            break;
        case GroundPricePosition::Right:
            outX = labelX + labelW + 6.0f;
            outY = labelY + (labelH - textH) * 0.5f;
            break;
        }
    }

    bool IsGameWindowFocused() {
        HWND fg = GetForegroundWindow();
        if (!fg) return false;
        // By window class: the title is localized.
        wchar_t cls[256] = {};
        GetClassNameW(fg, cls, 256);
        if (wcscmp(cls, L"POEWindowClass") == 0 || wcscmp(cls, L"POE2WindowClass") == 0)
            return true;
        // Our own windows (the overlay, the menu) by process: they have no fixed class or title. Without
        // this a click on the Runeshape window, which takes the focus from the game, would hide the whole
        // overlay.
        return IsOwnWindow(fg);
    }

    // The menu or the overlay: a window of this process.
    static bool IsOwnWindow(HWND window) {
        DWORD pid = 0;
        GetWindowThreadProcessId(window, &pid);
        return pid == GetCurrentProcessId();
    }

    // The name an inventory item is priced and memoised under. The host's snapshot carries both names
    // (desktop 347+): the Words name (a unique's name, but also an identified rare's random two-word name:
    // never a sign of a unique) and the base type. The game is read only for an item the snapshot has no
    // name for, once per inventory read (m_LiveNames): reading names on every frame costs 20-26 game reads
    // an item, 14,600 a frame for a quad stash tab and the backpack.
    const std::string& GetItemLookupName(const PluginSDK::InventoryItem& item) {
        if (!item.UniqueName.empty())
            return item.UniqueName;
        if (!item.BaseTypeName.empty())
            return item.BaseTypeName;
        static const std::string kNoName;
        if (!item.Address) return kNoName;
        auto it = m_LiveNames.find(item.Address);
        if (it != m_LiveNames.end()) return it->second;
        ++m_Frame.nameReads;
        std::string name = ctx()->Inventory.ReadItemUniqueName(item.Address);
        if (name.empty()) {
            ++m_Frame.nameReads;
            name = ctx()->Inventory.ReadItemBaseTypeName(item.Address);
        }
        return m_LiveNames.emplace(item.Address, std::move(name)).first->second;
    }

    // The name of an item on the ground: the unique name, else the base type (ReadItemUniqueName and
    // ReadItemBaseTypeName find the item inside the WorldItem container themselves). Only names that came
    // are kept; the ground scan tries a nameless entity again after a pause (GroundNameRetryDelay).
    std::string GroundLookupName(uint32_t entityId, uintptr_t address) {
        auto it = m_NameCache.find(entityId);
        if (it != m_NameCache.end()) return it->second;

        ++m_Frame.nameReads;
        std::string name = ctx()->Inventory.ReadItemUniqueName(address);
        if (name.empty()) {
            ++m_Frame.nameReads;
            name = ctx()->Inventory.ReadItemBaseTypeName(address);
        }
        if (!name.empty())
            m_NameCache[entityId] = name;
        return name;
    }
    std::string GetGroundLookupName(const PluginSDK::Entity& entity) {
        return GroundLookupName(entity.Id, entity.Address);
    }

    // Milliseconds of the performance counter.
    static double PerfNowMs() {
        static const LARGE_INTEGER freq = [] {
            LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f;
        }();
        LARGE_INTEGER c; QueryPerformanceCounter(&c);
        return static_cast<double>(c.QuadPart) * 1000.0 / static_cast<double>(freq.QuadPart);
    }

    // The price of a name, found or not, kept until the prices change. The misses are the reason: the host
    // answers an exact name at once, but searches its whole price database for a name without a price (most
    // gear and rares), and the overlays ask on every frame. Render thread only, so no lock.
    PluginSDK::PriceResult CachedLookupPrice(const std::string& name) {
        auto it = m_PriceCache.find(name);
        if (it != m_PriceCache.end()) {
            CachedPrice& cached = it->second;
            if (IconDue(cached.price, cached.iconRetryAt) && TakeIconRetry())
                RetryIcon(cached.price, name, cached.iconRetryAt);
            return cached.price;
        }
        PluginSDK::PriceResult r = ctx()->Prices.LookupPrice(name);
        m_PriceCache.emplace(name, CachedPrice{ r, m_FrameNow + kIconRetryInterval });
        return r;
    }

    // A price found before its item icon was on disk has no icon: the host's icon worker was still
    // downloading it (a first start, a new league, new price rows), and a finished download moves no price
    // revision. Such a price (in the item memo, a ground resolve, the name cache) asks the host for its
    // icon again, by the name it was priced by (a price-database lookup, no game read), every
    // kIconRetryInterval and at most kIconRetriesPerFrame / kIconRetryBudgetMs a frame (a name the host
    // matches by its words is a scan of the whole database); a retry over the budget waits for a later
    // frame.
    bool IconDue(const PluginSDK::PriceResult& price, std::chrono::steady_clock::time_point retryAt) const {
        return price.found && price.iconPath.empty() && m_FrameNow >= retryAt;
    }
    bool TakeIconRetry() {
        if (m_Frame.iconRetries >= kIconRetriesPerFrame) return false;
        if (m_Frame.iconRetries > 0 && m_Frame.iconRetryMs >= kIconRetryBudgetMs) return false;
        ++m_Frame.iconRetries;
        return true;
    }
    void RetryIcon(PluginSDK::PriceResult& price, const std::string& priceName,
                   std::chrono::steady_clock::time_point& retryAt) {
        const double t0 = PerfNowMs();
        retryAt = m_FrameNow + kIconRetryInterval;
        const PluginSDK::PriceResult again = ctx()->Prices.LookupPrice(priceName);
        if (again.found && !again.iconPath.empty()) price.iconPath = again.iconPath;
        m_Frame.iconRetryMs += PerfNowMs() - t0;
    }

    // An item's price and the English name it was priced by ("" when priced by the shown name).
    struct ItemQuote {
        PluginSDK::PriceResult price;
        std::string english;
        // The name the price rules compare (the selected currency is never priced on itself).
        std::string IdentityName(const std::string& shown) const { return english.empty() ? shown : english; }
    };

    // Something of an item could not be read (the game was updating it, the read was refused): it is read
    // again after 0.5 s, 1 s and 2 s, and then the answer so far stays. Bounded, because some answers never
    // change: an item whose base has no English name, and a normal item priced through a unique's base,
    // whose rarity 0 is also the host's "could not be read".
    static constexpr std::chrono::steady_clock::time_point kNever = (std::chrono::steady_clock::time_point::max)();
    class ReadRetry {
    public:
        bool Due(std::chrono::steady_clock::time_point now) const { return now >= m_At; }
        void Failed(std::chrono::steady_clock::time_point now) {
            m_At = m_Failures < 3 ? now + std::chrono::milliseconds(NINJA_PRICER_READ_RETRY_MS << m_Failures) : kNever;
            ++m_Failures;
        }
        void Settle() { m_At = kNever; }
    private:
        int m_Failures = 0;
        std::chrono::steady_clock::time_point m_At = kNever;
    };

    // An item's price as the memo keeps it, per item address: the name it was priced under, what the
    // snapshot showed of the item then (a fingerprint: the address may later hold another item), and the
    // rarity when the price's category needs it. Dropped with the prices (InvalidatePrices), on an area
    // change, and when the address holds another item.
    struct ItemMemo {
        std::string name;
        uint64_t fingerprint = 0;
        ItemQuote quote;
        bool identityKnown = false;   // false: the item could not be read, priced by the shown name
        int rarity = -1;              // -1: not read (the category needs none)
        ReadRetry retry;              // when to read again what could not be read
        uint64_t lastUseFrame = 0;
        std::chrono::steady_clock::time_point iconRetryAt{};   // IconDue
    };

    static uint64_t HashCombine(uint64_t seed, uint64_t value) {
        return seed ^ (value + 0x9E3779B97F4A7C15ull + (seed << 6) + (seed >> 2));
    }
    static uint64_t NameFingerprint(const std::string& name) {
        return HashCombine(0x6E616D65ull, std::hash<std::string>{}(name));
    }
    // What the host's snapshot shows of an inventory item: another item at the same address (the game
    // reuses freed item memory) gets another fingerprint. A listing carries no rarity, item level,
    // identified or corrupted state (always 0): identifying an item shows here through its unique name.
    static uint64_t ItemFingerprint(const PluginSDK::InventoryItem& item, const std::string& name) {
        uint64_t h = NameFingerprint(name);
        h = HashCombine(h, std::hash<std::string>{}(item.Path));
        h = HashCombine(h, std::hash<std::string>{}(item.UniqueName));
        h = HashCombine(h, std::hash<std::string>{}(item.BaseTypeName));
        return HashCombine(h, (static_cast<uint64_t>(item.Width) << 16) ^ static_cast<uint64_t>(item.Height));
    }

    ItemMemo* FindItemMemo(uintptr_t address, const std::string& name, uint64_t fingerprint) {
        auto it = m_ItemMemo.find(address);
        if (it == m_ItemMemo.end() || it->second.fingerprint != fingerprint || it->second.name != name)
            return nullptr;
        it->second.lastUseFrame = m_FrameIndex;
        return &it->second;
    }

    // Prices an item and keeps it in the memo, replacing what the address held before.
    ItemMemo& StoreItemMemo(uintptr_t address, const std::string& name, uint64_t fingerprint, bool withRarity) {
        if (m_ItemMemo.size() >= kItemMemoCap && m_ItemMemo.find(address) == m_ItemMemo.end())
            EvictItemMemo();
        ItemMemo& memo = m_ItemMemo[address];
        memo = ItemMemo{};
        memo.name = name;
        memo.fingerprint = fingerprint;
        memo.lastUseFrame = m_FrameIndex;
        FillItemMemo(memo, address, withRarity);
        return memo;
    }

    // Reads what the memo does not know of its item yet: the price by its identity (a host lookup: about 30
    // game reads and up to two price-database searches) and, withRarity, the rarity when the price's
    // category needs it (the unique-category guard, see ResolveGroundItem). The rarity is never taken from
    // the snapshot's unique name: the host fills that from the item's Words, which an identified rare
    // carries too, and the base of a rare can be priced in a unique category (the base-type alias of its
    // uniques).
    void FillItemMemo(ItemMemo& memo, uintptr_t address, bool withRarity) {
        if (!memo.identityKnown) {
            ItemQuote q;
            if (ctx()->Prices.CanLookupByItem()) {
                q.price = ctx()->Prices.LookupPriceByItem(address, &q.english);
                memo.identityKnown = !q.english.empty();
                if (!memo.identityKnown) q.price = CachedLookupPrice(memo.name);   // the item could not be read
            } else {
                q.price = CachedLookupPrice(memo.name);   // an older host prices by the shown name
                memo.identityKnown = true;
            }
            ++m_Frame.priceLookups;
            memo.quote = std::move(q);
            memo.iconRetryAt = m_FrameNow + kIconRetryInterval;
        }
        bool read = memo.identityKnown;
        if (withRarity && memo.quote.price.found && IsUniqueCategory(memo.quote.price.category)) {
            if (memo.rarity <= 0) {
                ++m_Frame.rarityReads;
                memo.rarity = ctx()->Inventory.ReadItemRarity(address);
            }
            if (memo.rarity <= 0) read = false;
        }
        if (read) memo.retry.Settle();
        else memo.retry.Failed(m_FrameNow);
    }

    // The memo is full: the items no grid drew in this frame or the last one go (a tab looked at earlier,
    // items sold or moved). The drawn ones stay: a cleared memo would price every one of them again.
    void EvictItemMemo() {
        for (auto it = m_ItemMemo.begin(); it != m_ItemMemo.end(); ) {
            if (it->second.lastUseFrame + 1 < m_FrameIndex) it = m_ItemMemo.erase(it);
            else ++it;
        }
        if (m_ItemMemo.size() >= kItemMemoCap) m_ItemMemo.clear();   // more items drawn than it holds
    }

    // The per-frame budget for pricing drawn items the memo does not hold. It spreads the moments when
    // everything must be priced again (the first read in an area, a price revision, a custom price saved)
    // over frames; the prices already known are drawn meanwhile, stale ones never.
    bool TakeResolveBudget() {
        if (m_Frame.itemResolves >= kResolvesPerFrame) return false;
        if (m_Frame.itemResolves > 0 && m_Frame.resolveMs >= kResolveBudgetMs) return false;
        ++m_Frame.itemResolves;
        return true;
    }

    // A drawn inventory item's memo; nullptr while it waits for the budget of a later frame. What could not
    // be read of a known item is read again when it is due, within the same budget but never while an item
    // without a price waits for it; the answer so far is drawn meanwhile.
    const ItemMemo* DrawnItemPrice(const PluginSDK::InventoryItem& item, const std::string& name) {
        if (!item.Address) {
            m_NoAddressMemo.quote = { CachedLookupPrice(name), {} };
            return &m_NoAddressMemo;
        }
        const uint64_t fingerprint = ItemFingerprint(item, name);
        ItemMemo* memo = FindItemMemo(item.Address, name, fingerprint);
        if (memo && !memo->retry.Due(m_FrameNow)) {
            if (m_ShowItemIcons && IconDue(memo->quote.price, memo->iconRetryAt) && TakeIconRetry())
                RetryIcon(memo->quote.price, memo->quote.IdentityName(name), memo->iconRetryAt);
            return memo;
        }
        if (memo && m_FrameIndex <= m_LastPendingFrame + 1) return memo;
        if (!TakeResolveBudget()) {
            if (!memo) {
                ++m_Frame.pendingItems;
                m_LastPendingFrame = m_FrameIndex;
            }
            return memo;
        }
        const double t0 = PerfNowMs();
        if (memo) FillItemMemo(*memo, item.Address, /*withRarity=*/true);
        else memo = &StoreItemMemo(item.Address, name, fingerprint, /*withRarity=*/true);
        const double spent = PerfNowMs() - t0;
        m_Frame.resolveMs += spent;
        m_PerfLookupMs += spent;
        return memo;
    }

    // The price of an item on the ground by its identity (desktop 371+: the host prices its unique,
    // unidentified-unique art or base type by the English name, so every game language gets the English
    // item's price); else by `name`, the name the game shows: an older host, or an item the host could not
    // read, which is asked for again when that is due, or at once with readAgain. A known item without a
    // price is never priced by its shown name. Memoised per address (ItemMemo).
    ItemMemo& CachedItemMemo(uintptr_t address, const std::string& name, bool readAgain = false) {
        const uint64_t fingerprint = NameFingerprint(name);
        ItemMemo* memo = FindItemMemo(address, name, fingerprint);
        if (!memo) return StoreItemMemo(address, name, fingerprint, /*withRarity=*/false);
        if (!memo->identityKnown && (readAgain || memo->retry.Due(m_FrameNow)))
            FillItemMemo(*memo, address, /*withRarity=*/false);
        return *memo;
    }

    // The ground scan's CachedItemMemo, with the time and the counts of the Debug tab.
    const ItemMemo& TimedItemLookup(uintptr_t address, const std::string& name) {
        double t0 = PerfNowMs();
        const ItemMemo& memo = CachedItemMemo(address, name, /*readAgain=*/true);
        m_PerfLookupMs += (PerfNowMs() - t0);
        if (memo.quote.price.found) ++m_PerfLookupExact;
        else                        ++m_PerfLookupMiss;
        return memo;
    }

    // The parent of a UI element; 0 when it cannot be read.
    uintptr_t UiParent(uintptr_t addr) {
        return addr ? ctx()->Ui.Read(addr).ParentAddress : 0;
    }

    std::string ReadUiStringId(uintptr_t elemAddr) {
        if (!elemAddr) return std::string();
        return ctx()->Ui.GetStringId(elemAddr);
    }

    // The panel's title and reward-label template in the game's language, then the English ones
    // (RuneshapeLabel.h). Asked again when the game's language changes and every 2 s (the host may install
    // its game texts after the first ask).
    void RefreshRuneshapeTexts() {
        const auto now = std::chrono::steady_clock::now();
        const uint64_t languageRevision = ctx()->Lang.GameLanguage().revision;
        if (!m_RsTitles.empty() && languageRevision == m_RsTextsLanguage &&
            now - m_RsTextsAt < std::chrono::seconds(2)) return;
        m_RsTextsAt = now;
        m_RsTextsLanguage = languageRevision;
        const std::string title = ctx()->Lang.GameString(std::string(NinjaRuneshape::kTitleId).c_str());
        const std::string label = ctx()->Lang.GameString(std::string(NinjaRuneshape::kLabelId).c_str());
        m_RsTitles = NinjaRuneshape::Candidates(title, NinjaRuneshape::kEnglishTitle);
        m_RsTemplates = NinjaRuneshape::Candidates(label, NinjaRuneshape::kEnglishTemplate);
    }

    // NinjaRuneshape::ParseReward with the panel texts RefreshRuneshapeTexts last read (the search and each
    // scan refresh them first). Rewards named only by a unique's class ("Unique Belt") are not refused
    // here: the host gives such a name no price by itself, and a custom price the user set for it stays
    // valid.
    bool ParseReward(const std::string& label, int& outQty, std::string& outName) const {
        return NinjaRuneshape::ParseReward(label, m_RsTitles, m_RsTemplates, outQty, outName);
    }

    // A recipe row's reward label: the first child with a StringId (the symbol icons carry none). 0 when it
    // has no label.
    uintptr_t GetRowLabelElement(uintptr_t row) {
        if (!row) return 0;
        for (uintptr_t c : ctx()->Ui.GetChildren(row)) {
            if (c && !ctx()->Ui.GetStringId(c).empty())
                return c;
        }
        return 0;
    }

    // A displayed recipe row has rune-symbol icons as children (about 50x50 unscaled). The label-only rows
    // of the reward pools ("Bonus Reward", ...) have none: this tells the recipe list from the pools.
    bool RowHasSymbol(uintptr_t row) {
        if (!row) return false;
        for (uintptr_t c : ctx()->Ui.GetChildren(row)) {
            if (!c) continue;
            PluginSDK::UiElement e = ctx()->Ui.Read(c);
            if (e.Valid && e.UnscaledWidth >= 30.0f && e.UnscaledWidth <= 80.0f
                        && e.UnscaledHeight >= 30.0f && e.UnscaledHeight <= 80.0f)
                return true;
        }
        return false;
    }

    // The number of a recipe row's rune symbols (as RowHasSymbol finds them): the recipe's size, which
    // tells rewards of the same name from recipes of different size apart.
    int CountRowSymbols(uintptr_t row) {
        if (!row) return 0;
        int n = 0;
        for (uintptr_t c : ctx()->Ui.GetChildren(row)) {
            if (!c) continue;
            PluginSDK::UiElement e = ctx()->Ui.Read(c);
            if (e.Valid && e.UnscaledWidth >= 30.0f && e.UnscaledWidth <= 80.0f
                        && e.UnscaledHeight >= 30.0f && e.UnscaledHeight <= 80.0f)
                ++n;
        }
        return n;
    }

    // The panel search (FindRuneshapeRowList), a breadth-first walk that goes on across frames: the visible
    // UI tree from the true root to the panel's title (at most kTitleWalkNodes elements), then the panel's
    // window to one recipe row's label (at most kRecipeWalkNodes), with at most kUiWalkNodesPerFrame
    // elements and kUiWalkBudgetMs a frame (about five game reads an element).
    struct RuneshapeWalk {
        enum class Phase { Idle, Title, Recipe };
        Phase phase = Phase::Idle;
        uintptr_t urs = 0;      // the true UI root (the title phase's root)
        uintptr_t root = 0;     // this phase's root: urs, or the panel's window
        std::vector<uintptr_t> queue;
        size_t head = 0;
        std::unordered_set<uintptr_t> seen;
        int visited = 0;        // elements walked in this phase
        void Start(Phase p, uintptr_t r) {
            phase = p; root = r; queue.assign(1, r); head = 0; seen.clear(); visited = 0;
        }
        void Stop() { phase = Phase::Idle; queue.clear(); seen.clear(); }
        bool Active() const { return phase != Phase::Idle; }
    };

    // The search ended, found or not: its backoff counts from here.
    void FinishRuneshapeWalk() {
        m_RsWalk.Stop();
        m_RuneshapeDiscover.Done(m_FrameIndex);
    }

    // Walks on within this frame's budget. Returns the recipe list once found (and keeps it with the
    // panel's window), else 0: still walking, or not found (the walk ended).
    uintptr_t AdvanceRuneshapeWalk() {
        RuneshapeWalk& w = m_RsWalk;
        const double t0 = PerfNowMs();
        int walked = 0;
        while (w.Active()) {
            if (m_Frame.uiNodes >= kUiWalkNodesPerFrame ||
                (walked > 0 && PerfNowMs() - t0 >= kUiWalkBudgetMs)) return 0;   // on the next frame
            const bool title = w.phase == RuneshapeWalk::Phase::Title;
            if (w.head >= w.queue.size() || w.visited >= (title ? kTitleWalkNodes : kRecipeWalkNodes)) {
                FinishRuneshapeWalk();   // not found
                return 0;
            }
            const uintptr_t node = w.queue[w.head++];
            if (!node || !w.seen.insert(node).second) continue;
            ++w.visited;
            ++walked;
            ++m_Frame.uiNodes;
            const std::string id = ReadUiStringId(node);
            if (title) {
                // The title is the stable anchor. The walk goes through visible elements only, so it
                // reaches the title only while the panel is open, which also keeps the walk cheap.
                if (!id.empty() && NinjaRuneshape::TitleMatches(id, m_RsTitles)) {
                    // Up to the panel's window (the direct child of urs): its own visible bit tells
                    // ScanRuneshapeRows whether the panel is open.
                    uintptr_t window = node;
                    for (int i = 0; i < 16; i++) {
                        uintptr_t p = UiParent(window);
                        if (p == w.urs || p == 0) break;
                        window = p;
                    }
                    w.Start(RuneshapeWalk::Phase::Recipe, window);
                    continue;
                }
                if (node == w.root || ctx()->Ui.IsVisible(node)) {
                    for (uintptr_t c : ctx()->Ui.GetChildren(node))
                        if (c && !w.seen.count(c)) w.queue.push_back(c);
                }
                continue;
            }
            // One recipe row's label inside the window: a reward label whose row (its parent) has rune
            // symbols, so a recipe row and not an entry of a reward pool. The row's parent is the list.
            if (!id.empty()) {
                int qty; std::string name;
                if (ParseReward(id, qty, name) && RowHasSymbol(ctx()->Ui.Read(node).ParentAddress)) {
                    const uintptr_t window = w.root;
                    const uintptr_t row = UiParent(node);
                    const uintptr_t list = row ? UiParent(row) : 0;
                    FinishRuneshapeWalk();
                    if (!list) return 0;
                    m_RuneshapeWindowAddr = window;
                    m_RuneshapeListAddr = list;
                    return list;
                }
            }
            for (uintptr_t c : ctx()->Ui.GetChildren(node))
                if (c && !w.seen.count(c)) w.queue.push_back(c);
        }
        return 0;
    }

    // The recipe list of the open "Runeshape Combinations" panel (the list whose rows carry rune symbols,
    // not the flat reward pools), 0 when the panel is not there. A list found before is only checked,
    // without a walk. A walk that does not end in its first frame goes on in the next ones (DrawFrame).
    uintptr_t FindRuneshapeRowList() {
        if (m_RuneshapeListAddr) {
            for (uintptr_t row : ctx()->Ui.GetChildren(m_RuneshapeListAddr)) {
                if (GetRowLabelElement(row)) return m_RuneshapeListAddr;
            }
            m_RuneshapeListAddr = 0;   // gone: searched for again below
            m_RuneshapeWindowAddr = 0;
        }
        if (m_RsWalk.Active()) return AdvanceRuneshapeWalk();   // a search goes on

        // The backoff of the search while no list is known: before the panel is first opened in an area, or
        // after the game removed it. 800 ms keeps the first prices quick, and the walk is cheap while the
        // panel is shut. The panel belongs to a monolith: with no Runeshape device resolved in the area
        // (most maps) the search runs only every 5 s, a fallback for a host that stops finding devices
        // after a game patch. Both count from the END of the last search, so a search slower than its
        // backoff cannot repeat on every frame.
        const auto now = std::chrono::steady_clock::now();
        if (!m_RuneshapeDiscover.Due(m_FrameIndex, now, Interval(800))) return 0;
        if (!m_RuneshapeDiscover.Due(m_FrameIndex, now, Interval(5000)) &&
            ctx()->Runeshape.Runeshapes().empty()) return 0;

        // True UI root = parent of the HUD root that GetUiRoot() returns.
        const uintptr_t hudRoot = ctx()->Ui.GetUiRoot();
        const uintptr_t urs = hudRoot ? UiParent(hudRoot) : 0;
        if (!urs) {
            m_RuneshapeDiscover.Done(m_FrameIndex);
            return 0;
        }
        RefreshRuneshapeTexts();
        m_RsWalk.urs = urs;
        m_RsWalk.Start(RuneshapeWalk::Phase::Title, urs);
        return AdvanceRuneshapeWalk();
    }

    // A chaos value in the display currency.
    float ChaosToDisplay(float chaosVal, float divineInChaos, float exaltedInChaos) const {
        switch (m_DisplayCurrency) {
        case DisplayCurrency::Divine:
            return (divineInChaos > 0.0f) ? chaosVal / divineInChaos : 0.0f;
        case DisplayCurrency::Exalted:
            return (exaltedInChaos > 0.0f) ? chaosVal / exaltedInChaos : 0.0f;
        case DisplayCurrency::Chaos:
        default:
            return chaosVal;
        }
    }

    void DrawRuneshapeWindow() {
        auto rs = ctx()->Runeshape.Runeshapes();

        bool menuVisible = ctx()->Game.IsMenuVisible();

        // Hide-on-hover: the window vanishes while the cursor is inside last frame's window rectangle. The
        // rectangle is kept while the window is hidden, so it stays gone until the cursor leaves that area
        // (no flicker). Never while the program's menu is open, so that the window can be configured,
        // dragged and collapsed then, and never out of the game (the rectangle and the mouse are
        // game-client pixels; last frame's mode, as this runs before the window).
        if (m_RuneshapeWinHideOnHover && !menuVisible && !m_RuneshapeWinDetached &&
            m_RuneshapeWinRectValid) {
            const ImVec2 mp = ImGui::GetIO().MousePos;
            if (mp.x >= m_RuneshapeWinRectMin.x && mp.x < m_RuneshapeWinRectMax.x &&
                mp.y >= m_RuneshapeWinRectMin.y && mp.y < m_RuneshapeWinRectMax.y)
                return;
        }

        // Drawn only when there is something to show or the menu is open. In the game the window asks for
        // overlay input, so that it can be dragged and collapsed: the host then lets the mouse through to
        // the game everywhere except over a window that takes it (a collapsed window's title bar counts).
        // Out of the game the window takes the mouse by itself.
        if (rs.empty() && !menuVisible) return;
        m_OverlayInputWanted = !m_RuneshapeWinDetached;
        // Before the window: the host reads the request for the window's gear button.
        if (m_OverlayInputWanted) ctx()->Overlay.SetWantsOverlayInput(true);

        // No NoInputs / NoMove: the title bar is the drag handle, and the overlay-input request above
        // already keeps clicks beside the window for the game.
        ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoSavedSettings |
                                 ImGuiWindowFlags_NoFocusOnAppearing |
                                 ImGuiWindowFlags_NoScrollbar;

        // The host owns the window's place, collapse state and gear menu (lock, in / out of game, reset
        // position, close). The saved position only seeds its store once. Close clears
        // m_ShowRuneshapeWindow; the "Runeshape window" checkbox brings the window back.
        PluginSDK::InfoWindowOptions o;
        o.id = "runeshape";
        o.title = I18n::Tr("rswin_title");
        o.flags = flags;
        o.defaultPos = ImVec2(100.0f, 100.0f);
        o.legacyPos = ImVec2(m_RuneshapeWinX, m_RuneshapeWinY);
        o.legacyCollapsed = m_RuneshapeWinCollapsed ? 1 : 0;

        ImGui::SetNextWindowBgAlpha(m_RuneshapeWinAlpha);
        {
            PluginSDK::InfoWindow window(ctx()->Overlay, o, &m_ShowRuneshapeWindow);
            const bool began = window.Began();   // also collapsed
            if (began) m_RuneshapeWinDetached = window.Detached();
            // The rectangle for hide-on-hover on the next frame (collapsed: the title bar only).
            if (began && !window.Detached()) {
                const ImVec2 wp = ImGui::GetWindowPos();
                const ImVec2 ws = ImGui::GetWindowSize();
                m_RuneshapeWinRectMin = wp;
                m_RuneshapeWinRectMax = ImVec2(wp.x + ws.x, wp.y + ws.y);
                m_RuneshapeWinRectValid = true;
            } else if (began) {
                m_RuneshapeWinRectValid = false;
            }
            if (window) DrawRuneshapeWindowContents(rs);
        }
        if (!m_ShowRuneshapeWindow) SaveSettings();   // closed from the title-bar X or the gear menu
    }

    // The Runeshape window's contents, while it is open and not collapsed.
    void DrawRuneshapeWindowContents(const std::vector<PluginSDK::Runeshape>& rs) {
        auto rates = ctx()->Prices.GetRates();
        float divInChaos  = (rates.divineInChaos  > 0.0f) ? rates.divineInChaos  : m_CachedDivineInChaos;
        float exInChaos   = (rates.exaltedInChaos > 0.0f) ? rates.exaltedInChaos
                          : (m_CachedExaltedInChaos > 0.0f ? m_CachedExaltedInChaos : 0.0f);

        if (rs.empty()) {
            ImGui::TextDisabled("%s", I18n::Tr("rswin_none"));
        } else {
            float baseFontSize = ImGui::GetFontSize() * m_TextScale;
            const float kSquareSz = baseFontSize * 1.1f;

            for (const auto& r : rs) {
                auto rewards = ctx()->Runeshape.Rewards(r.entityId);
                const bool completed = r.completed;   // activated and cleared: a gray entry

                // The header shows, left to right: [rune sockets] [best price] [weight]. Everything is
                // measured first, so that the auto-resized window reserves the room. The anchor rune is not
                // named: it is visible in its socket.
                const float lineH = ImGui::GetTextLineHeight();
                const float slotSz  = lineH;
                const float slotGap = 3.0f;
                const float dotsW = (m_RsShowHdrRunes && r.holeCount > 0)
                    ? (r.holeCount * slotSz + (r.holeCount - 1) * slotGap) : 0.0f;

                bool  bestPriced = m_RsShowHdrBest &&
                                   (r.bestIndex >= 0 &&
                                    r.bestIndex < static_cast<int>(rewards.size()) &&
                                    rewards[r.bestIndex].priced);
                float bestDisplay = 0.0f;
                const CurrencyTex* ctex = nullptr;
                std::string bestNum, bestText;   // bestNum beside an icon, or bestText with a letter suffix
                float priceW = 0.0f;
                if (bestPriced) {
                    bestDisplay = ChaosToDisplay(rewards[r.bestIndex].totalChaos, divInChaos, exInChaos);
                    bestPriced = ShouldShowPrice(rewards[r.bestIndex].name, bestDisplay);
                }
                if (bestPriced) {
                    // Text is also the fallback when the icon texture is missing.
                    ctex = (m_RuneshapeWinPriceStyle == PriceDisplayStyle::Image)
                         ? GetCurrencyTexture(m_DisplayCurrency) : nullptr;
                    if (ctex && ctex->valid) {
                        bestNum = FormatPriceNumberLocal(bestDisplay);
                        const float iw = lineH * (ctex->h ? static_cast<float>(ctex->w) / static_cast<float>(ctex->h) : 1.0f);
                        priceW = iw + 4.0f + ImGui::CalcTextSize(bestNum.c_str()).x;
                    } else {
                        bestText = FormatPriceLocal(bestDisplay, m_DisplayCurrency);
                        priceW = ImGui::CalcTextSize(bestText.c_str()).x;
                    }
                }

                // The weight of the station's best combination (the host's weights: Radar -> RuneShape).
                char  hdrWBuf[16] = {};
                ImU32 hdrWCol = IM_COL32(190, 190, 190, 255);
                float hdrWW = 0.0f;
                if (m_ShowRuneshapeWeights) {
                    snprintf(hdrWBuf, sizeof(hdrWBuf),
                             (r.comboWeight > 0) ? "+%d" : "%d", r.comboWeight);
                    if (r.comboWeight > 0)      hdrWCol = IM_COL32(110, 235, 110, 255);
                    else if (r.comboWeight < 0) hdrWCol = IM_COL32(255, 110, 110, 255);
                    hdrWW = ImGui::CalcTextSize(hdrWBuf).x;
                }

                // The header's label is only padding of the reserved width: the sockets, price and weight
                // are drawn over it.
                const float reserve = dotsW + (priceW > 0.0f ? priceW + 10.0f : 0.0f)
                                    + (hdrWW > 0.0f ? hdrWW + 10.0f : 0.0f) + 8.0f;
                const float spaceW  = ImGui::CalcTextSize(" ").x;
                const int   padCnt  = (spaceW > 0.0f) ? static_cast<int>(ceilf(reserve / spaceW)) : 0;

                ImDrawList* dl = ImGui::GetWindowDrawList();
                if (m_RsShowHdrColor) {
                    const float frameH = ImGui::GetFrameHeight();
                    const float sqYOff = (frameH > kSquareSz) ? (frameH - kSquareSz) * 0.5f : 0.0f;
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    dl->AddRectFilled(ImVec2(p.x, p.y + sqYOff),
                                      ImVec2(p.x + kSquareSz, p.y + sqYOff + kSquareSz),
                                      completed ? IM_COL32(120, 120, 120, 255)
                                                : static_cast<ImU32>(r.color), 2.0f);
                    ImGui::Dummy(ImVec2(kSquareSz, frameH));
                    ImGui::SameLine();
                }

                // "###" and the colour: the collapsed state of a Runeshape colour holds across maps and
                // sessions.
                const bool wantOpen = (m_RuneshapeCollapsed.find(r.color) == m_RuneshapeCollapsed.end());
                ImGui::SetNextItemOpen(wantOpen);
                char header[256];
                snprintf(header, sizeof(header), "%s###rscol%08X",
                         std::string(static_cast<size_t>(padCnt), ' ').c_str(),
                         static_cast<unsigned>(r.color));
                const bool open = ImGui::CollapsingHeader(header, ImGuiTreeNodeFlags_DefaultOpen);
                if (open == !wantOpen) {   // user toggled this frame
                    if (open) m_RuneshapeCollapsed.erase(r.color); else m_RuneshapeCollapsed.insert(r.color);
                    SaveSettings();
                }

                {
                    const ImVec2 hmin = ImGui::GetItemRectMin();
                    const ImVec2 hmax = ImGui::GetItemRectMax(); (void)hmax;
                    const float  midY = (hmin.y + hmax.y) * 0.5f;
                    const ImU32  imgTint = completed ? IM_COL32(150, 150, 150, 200)
                                                     : IM_COL32(255, 255, 255, 255);
                    const ImU32  txtCol  = completed ? IM_COL32(150, 150, 150, 220)
                                                     : IM_COL32(255, 255, 255, 255);

                    float xl = hmin.x + ImGui::GetTreeNodeToLabelSpacing();

                    // 1) The rune sockets (slot 0 leftmost) in the look of the game's Remnant bar: purple
                    //    behind a rare rune, each slot filled with the best-priced recipe's rune (only the
                    //    anchor rune when no recipe is resolved), a golden crown over the propagating
                    //    slots. Circles when the pictures are missing.
                    if (m_RsShowHdrRunes) {
                        static const std::string kRsUi    = "Resources/runeshape/ui/";
                        static const std::string kRsRunes = "Resources/runeshape/runes/";
                        // Expedition2Runes rows, in order (as in
                        // resources/runeshape/expedition2_recipes.json).
                        static const char* kRuneNames[34] = {
                            "Fire", "Cold", "Lightning", "Tempest", "Momentum", "Bloodletting",
                            "Stone", "Adaptive", "Arcane", "Toxic", "Electrocuting", "Protective",
                            "Cyclonic", "Vision", "Tidal", "Rebirth", "Prismatic", "Gasp",
                            "Moon", "Celestial", "Opulent", "Rage", "Wisdom", "Sky",
                            "Earth", "Life", "Bond", "Ward", "Soul", "Death",
                            "Oath", "Time", "Power", "Bait",
                        };
                        const CurrencyTex* bgReg = GetItemTexture(kRsUi + "RuneBgRegular.png");
                        const CurrencyTex* bgPur = GetItemTexture(kRsUi + "RuneBgPurple.png");
                        const CurrencyTex* glow  = GetItemTexture(kRsUi + "RunePropagation.png");

                        for (int slot = 0; slot < r.holeCount; ++slot) {
                            bool prop = false;
                            for (int ps : r.propagatingSlots) if (ps == slot) { prop = true; break; }
                            int rIdx = (slot < static_cast<int>(r.bestRunes.size())) ? r.bestRunes[slot] : -1;
                            if (rIdx < 0 && r.anchorRuneIdx >= 0 && slot == r.anchorPos)
                                rIdx = r.anchorRuneIdx;
                            const bool slotRare = rIdx >= 23 && rIdx <= 32;

                            const ImVec2 p0(xl, midY - slotSz * 0.5f);
                            const ImVec2 p1(xl + slotSz, midY + slotSz * 0.5f);
                            const CurrencyTex* bg = (slotRare && bgPur) ? bgPur : bgReg;
                            if (bg && bg->valid) {
                                dl->AddImage(bg->id, p0, p1, ImVec2(0, 0), ImVec2(1, 1), imgTint);
                            } else {
                                const float dr = slotSz * 0.5f - 1.0f;
                                dl->AddCircleFilled(ImVec2(xl + slotSz * 0.5f, midY), dr, IM_COL32(20,20,20,200));
                                dl->AddCircleFilled(ImVec2(xl + slotSz * 0.5f, midY), dr - 1.0f,
                                                    prop ? IM_COL32(255,210,60,255) : IM_COL32(220,220,220,235));
                            }
                            const CurrencyTex* runeTex = (rIdx >= 0 && rIdx < 34)
                                ? GetItemTexture(kRsRunes + std::string(kRuneNames[rIdx]) + ".png") : nullptr;
                            if (runeTex && runeTex->valid) {
                                const float inset = slotSz * 0.14f;
                                dl->AddImage(runeTex->id, ImVec2(p0.x + inset, p0.y + inset),
                                             ImVec2(p1.x - inset, p1.y - inset),
                                             ImVec2(0, 0), ImVec2(1, 1), imgTint);
                            }
                            if (prop && !completed) {   // crown only while it still matters
                                if (glow && glow->valid) {
                                    // The game's proportions: a 108x176 picture on a 100 px socket, its arc
                                    // along the upper rim (top at the centre minus 1.2 sockets).
                                    const float cx2 = xl + slotSz * 0.5f;
                                    const float gw  = slotSz * 1.08f;
                                    const float gt  = midY - slotSz * 1.20f;
                                    dl->AddImage(glow->id, ImVec2(cx2 - gw * 0.5f, gt),
                                                 ImVec2(cx2 + gw * 0.5f, gt + slotSz * 1.76f));
                                } else if (bg && bg->valid) {
                                    dl->AddCircle(ImVec2(xl + slotSz * 0.5f, midY),
                                                  slotSz * 0.52f, IM_COL32(255,210,60,255), 0, 1.5f, ImDrawFlags_StrokeCenter);
                                }
                            }
                            xl += slotSz + ((slot + 1 < r.holeCount) ? slotGap : 0.0f);
                        }
                    }

                    // 2) The best price.
                    if (bestPriced) {
                        xl += 10.0f;
                        if (ctex && ctex->valid) {
                            const float iw = lineH * (ctex->h ? static_cast<float>(ctex->w) / static_cast<float>(ctex->h) : 1.0f);
                            dl->AddImage(ctex->id, ImVec2(xl, midY - lineH * 0.5f),
                                         ImVec2(xl + iw, midY + lineH * 0.5f),
                                         ImVec2(0, 0), ImVec2(1, 1), imgTint);
                            xl += iw + 4.0f;
                            dl->AddText(ImVec2(xl, midY - lineH * 0.5f), txtCol, bestNum.c_str());
                            xl += ImGui::CalcTextSize(bestNum.c_str()).x;
                        } else {
                            dl->AddText(ImVec2(xl, midY - lineH * 0.5f), txtCol, bestText.c_str());
                            xl += ImGui::CalcTextSize(bestText.c_str()).x;
                        }
                    }

                    // 3) The combination weight.
                    if (hdrWW > 0.0f) {
                        xl += 10.0f;
                        dl->AddText(ImVec2(xl, midY - lineH * 0.5f),
                                    completed ? txtCol : hdrWCol, hdrWBuf);
                    }
                }

                // The reward rows, dimmed for a cleared station: [icon] [name, quantity and text-style
                // price] [image-style price] [weight] [propagating runes]. SameLine runs BEFORE a segment,
                // never after it, so a hidden last segment cannot pull the next row onto this line. The
                // weights have a switch of their own and keep the rows alive with every row element off.
                const bool anyRowElement = m_RsShowRowIcon || m_RsShowRowName ||
                                           m_RsShowRowQty || m_RsShowRowPrice ||
                                           m_RsShowRowPropRunes || m_ShowRuneshapeWeights;
                if (open && !rewards.empty() && anyRowElement) {
                    if (completed) ImGui::PushStyleVar(ImGuiStyleVar_Alpha, 0.5f);
                    ImGui::Indent(kSquareSz + 4.0f);
                    // null: the text style, also when the icon texture is missing.
                    const CurrencyTex* rowCTex =
                        (m_RuneshapeWinPriceStyle == PriceDisplayStyle::Image)
                        ? GetCurrencyTexture(m_DisplayCurrency) : nullptr;
                    for (const auto& rw : rewards) {
                        bool lineStarted = false;

                        // 1) The reward's icon. Its path comes from the price database, so an unpriced
                        //    reward has none.
                        if (m_RsShowRowIcon && rw.priced) {
                            auto pr = CachedLookupPrice(rw.name);
                            const CurrencyTex* itex = GetItemTexture(pr.iconPath);
                            if (itex) {
                                float h = ImGui::GetTextLineHeight();
                                ImGui::Image(itex->id, ImVec2(h, h));
                                lineStarted = true;
                            }
                        }

                        // 2) Name and quantity, with a text-style price in the same text item.
                        std::string txt;
                        if (m_RsShowRowName) txt = rw.name;
                        if (m_RsShowRowQty) {
                            if (!txt.empty()) txt += "  ";
                            txt += "x" + std::to_string(rw.count);
                        }
                        std::string priceStr;   // set: an image-style price follows
                        const float displayVal = ChaosToDisplay(rw.totalChaos, divInChaos, exInChaos);
                        if (m_RsShowRowPrice && rw.priced && ShouldShowPrice(rw.name, displayVal)) {
                            if (rowCTex) {
                                priceStr = FormatPriceNumberLocal(displayVal);
                            } else {
                                if (!txt.empty()) txt += "   ";
                                txt += FormatPriceLocal(displayVal, m_DisplayCurrency);
                            }
                        }
                        if (!txt.empty()) {
                            if (lineStarted) ImGui::SameLine(0.0f, 4.0f);
                            if (rw.priced) ImGui::TextUnformatted(txt.c_str());
                            else           ImGui::TextDisabled("%s", txt.c_str());
                            lineStarted = true;
                        }

                        // 3) The image-style price: number and currency icon.
                        if (!priceStr.empty()) {
                            if (lineStarted) ImGui::SameLine(0.0f, 12.0f);
                            ImGui::TextUnformatted(priceStr.c_str());
                            ImGui::SameLine(0.0f, 4.0f);
                            const float ih = ImGui::GetTextLineHeight();
                            const float iw = ih * (rowCTex->h
                                ? static_cast<float>(rowCTex->w) / static_cast<float>(rowCTex->h) : 1.0f);
                            ImGui::Image(rowCTex->id, ImVec2(iw, ih));
                            lineStarted = true;
                        }

                        // 4) The rune weight of this combination.
                        if (m_ShowRuneshapeWeights) {
                            if (lineStarted) ImGui::SameLine(0.0f, 10.0f);
                            const ImVec4 wc = (rw.comboWeight > 0) ? ImVec4(0.43f, 0.92f, 0.43f, 1.0f)
                                            : (rw.comboWeight < 0) ? ImVec4(1.0f, 0.43f, 0.43f, 1.0f)
                                                                   : ImVec4(0.72f, 0.72f, 0.72f, 1.0f);
                            char wbuf[16];
                            snprintf(wbuf, sizeof(wbuf),
                                     (rw.comboWeight > 0) ? "+%d" : "%d", rw.comboWeight);
                            ImGui::TextColored(wc, "%s", wbuf);
                            if (ImGui::IsItemHovered())
                                ImGui::SetTooltip("%s", I18n::Tr("rswin_weight_tooltip"));
                            lineStarted = true;
                        }

                        // 5) The propagating runes: their icons with a thin gold ring, then their names,
                        //    purple when one is rare.
                        if (m_RsShowRowPropRunes && rw.propagatingCount > 0 && !rw.propagatingRunes.empty()) {
                            if (lineStarted) ImGui::SameLine(0.0f, 10.0f);
                            ImDrawList* rdl = ImGui::GetWindowDrawList();
                            const float  lh  = ImGui::GetTextLineHeight();
                            const ImVec2 cp  = ImGui::GetCursorScreenPos();

                            static const std::string kRsRunes = "Resources/runeshape/runes/";
                            float px = cp.x;
                            int   drawn = 0;
                            // rw.propagatingRunes = "Power" / "Cold, Time" — split on ", ".
                            for (size_t pos = 0; pos < rw.propagatingRunes.size(); ) {
                                size_t comma = rw.propagatingRunes.find(", ", pos);
                                std::string rn = rw.propagatingRunes.substr(
                                    pos, comma == std::string::npos ? std::string::npos : comma - pos);
                                pos = (comma == std::string::npos) ? rw.propagatingRunes.size() : comma + 2;
                                const CurrencyTex* t = rn.empty() ? nullptr : GetItemTexture(kRsRunes + rn + ".png");
                                if (!t || !t->valid) continue;
                                rdl->AddImage(t->id, ImVec2(px, cp.y), ImVec2(px + lh, cp.y + lh));
                                rdl->AddCircle(ImVec2(px + lh * 0.5f, cp.y + lh * 0.5f),
                                               lh * 0.55f, IM_COL32(255, 210, 60, 220), 0, 1.2f, ImDrawFlags_StrokeCenter);
                                px += lh + 4.0f;
                                ++drawn;
                            }
                            if (drawn == 0) {   // the icons are missing: a gold dot
                                const float rad = lh * 0.26f;
                                rdl->AddCircleFilled(ImVec2(cp.x + rad, cp.y + lh * 0.5f), rad,
                                                     IM_COL32(255, 210, 60, 255));
                                px = cp.x + rad * 2.0f;
                            }
                            ImGui::Dummy(ImVec2((px - cp.x) + 4.0f, lh));
                            ImGui::SameLine(0.0f, 0.0f);
                            const ImVec4 rcol = rw.propagatingHasRare
                                ? ImVec4(0.80f, 0.52f, 1.0f, 1.0f)   // purple = rare / valuable
                                : ImVec4(1.0f, 0.82f, 0.27f, 1.0f);  // gold
                            ImGui::TextColored(rcol, "%s", rw.propagatingRunes.c_str());
                            if (ImGui::IsItemHovered())
                                ImGui::SetTooltip("%s", I18n::Tr("rswin_propagating_tooltip"));
                        }
                    }
                    ImGui::Unindent(kSquareSz + 4.0f);
                    if (completed) ImGui::PopStyleVar();
                }

                ImGui::Spacing();
            }
        }
    }

    // Rebuilds m_RuneshapeRows, the priced or weighted rows of the open panel, on the 400 ms tick. No
    // geometry is kept: a rectangle is stale after one scroll step, so DrawRuneshapeOverlay reads them on
    // every frame.
    void ScanRuneshapeRows() {
        m_RuneshapeRows.clear();
        if (!m_ShowRuneshapePrices && !m_ShowRuneshapeWeights) return;

        uintptr_t list = FindRuneshapeRowList();
        if (!list) return;
        // The window's own visible bit clears when the panel closes, while its elements and their bits
        // stay.
        if (m_RuneshapeWindowAddr && !ctx()->Ui.IsVisible(m_RuneshapeWindowAddr)) return;
        RefreshRuneshapeTexts();   // the label templates of the game language (ParseReward)

        // The clip chain: the list and its ancestors up to the panel's window.
        m_RuneshapeClipChain.clear();
        for (uintptr_t node = list; node && m_RuneshapeClipChain.size() < 8; node = UiParent(node)) {
            m_RuneshapeClipChain.push_back(node);
            if (node == m_RuneshapeWindowAddr) break;
        }

        // The rewards of every resolved station, by the host's English names. A row gets a weight only when
        // its match is unambiguous (NinjaRuneshape::RewardIndex::Match): the panel's rows carry rune
        // symbols, not rune ids, so a row's combination cannot be read back.
        NinjaRuneshape::RewardIndex rewards;
        for (const auto& st : ctx()->Runeshape.Runeshapes()) {
            for (const auto& rw : ctx()->Runeshape.Rewards(st.entityId)) {
                if (rw.name.empty()) continue;
                rewards.Add({ rw.name, rw.count, rw.recipeSize, rw.comboWeight, rw.priced, rw.unitChaos });
            }
        }

        for (uintptr_t row : ctx()->Ui.GetChildren(list)) {
            // The list holds hundreds of rows. Those the game does not lay out have no visible bit of their
            // own and lie at y 0, where their prices would smear over the top of the panel. Rows scrolled
            // out of a long list keep the bit: the draw pass clips them by geometry.
            if (!ctx()->Ui.IsVisible(row)) continue;

            uintptr_t label = GetRowLabelElement(row);
            if (!label) continue;
            std::string text = ReadUiStringId(label);
            int qty; std::string name;
            if (!ParseReward(text, qty, name)) continue;

            RuneshapeRow rr;
            rr.rowAddr = row;
            rr.labelAddr = label;

            // The row's price, and the reward it stands for among the stations' rewards: its weight and
            // English name.
            const PluginSDK::PriceResult price = CachedLookupPrice(name);
            const NinjaRuneshape::RowMatch match = rewards.Empty()
                ? NinjaRuneshape::RowMatch{}
                : rewards.Match(name, qty, CountRowSymbols(row), price.found, price.chaos);

            if (m_ShowRuneshapePrices && price.found) {
                float total = GetDisplayValue(price, m_DisplayCurrency) * qty;
                // The currency rule compares the English name, as the item path does.
                if (ShouldShowPrice(match.english.empty() ? name : match.english, total)) {
                    rr.total = total;
                    rr.chaos = price.chaos * qty;
                    rr.iconPath = price.iconPath;
                }
            }

            if (m_ShowRuneshapeWeights && match.hasWeight) {
                rr.hasWeight = true;
                rr.weight = match.weight;
            }

            if (rr.total < 0.001f && !rr.hasWeight) continue;
            m_RuneshapeRows.push_back(rr);
        }
    }

    // Screen rects of UI elements in one batched host call; one call per element where the
    // host does not answer the batch (it answers none ok then).
    std::vector<PluginSDK::UiService::ScreenRect> ScreenRects(const std::vector<uintptr_t>& addrs) {
        std::vector<PluginSDK::UiService::ScreenRect> rects = ctx()->Ui.ComputeScreenRects(addrs);
        for (const auto& r : rects)
            if (r.ok) return rects;
        for (size_t i = 0; i < addrs.size(); ++i) {
            auto& r = rects[i];
            r.ok = ctx()->Ui.ComputeScreenRect(addrs[i], r.x, r.y, r.w, r.h);
        }
        return rects;
    }

    // Draws the rows with this frame's geometry. The price stands LEFT of the reward's label, in the gap
    // between the symbols and the text, so it never passes the panel's right edge.
    //
    // Scrolling: the game lays out all rows of a long list at their true positions and clips them when it
    // renders, and a row scrolled out keeps its visible bit, so only geometry tells what is shown. The
    // viewport is the intersection of the containers' rectangles from the list up to the panel's window:
    // whichever of them clips bounds it, and one that is as tall as its content does no harm.
    void DrawRuneshapeOverlay() {
        if (m_RuneshapeRows.empty()) return;
        // Asked on every frame: the rows of the last scan must vanish at once when the panel closes.
        if (m_RuneshapeWindowAddr && !ctx()->Ui.IsVisible(m_RuneshapeWindowAddr)) return;

        // The clip chain's rects and the visible rows' label rects in one batched call (the
        // host walks each element's parents once for all of them).
        m_RectAddrs.assign(m_RuneshapeClipChain.begin(), m_RuneshapeClipChain.end());
        m_RectRows.clear();
        for (size_t i = 0; i < m_RuneshapeRows.size(); ++i) {
            if (!ctx()->Ui.IsVisible(m_RuneshapeRows[i].rowAddr)) continue;
            m_RectRows.push_back(i);
            m_RectAddrs.push_back(m_RuneshapeRows[i].labelAddr);
        }
        if (m_RectRows.empty()) return;
        const auto rects = ScreenRects(m_RectAddrs);
        const size_t chain = m_RuneshapeClipChain.size();

        PluginSDK::ScreenSize screen = ctx()->Game.GetScreenSize();
        float clipX0 = 0.0f, clipY0 = 0.0f;
        float clipX1 = screen.Width;
        float clipY1 = screen.Height;
        for (size_t i = 0; i < chain; ++i) {
            const auto& c = rects[i];
            if (c.ok && c.w > 1.0f && c.h > 1.0f) {
                clipX0 = (std::max)(clipX0, c.x);
                clipY0 = (std::max)(clipY0, c.y);
                clipX1 = (std::min)(clipX1, c.x + c.w);
                clipY1 = (std::min)(clipY1, c.y + c.h);
            }
        }
        if (clipX1 <= clipX0 || clipY1 <= clipY0) return;

        ImDrawList* dl = OverlayDrawList();
        float baseFontSize = ImGui::GetFontSize() * m_TextScale;

        // The plugin's own checkbox decides here and in the Runeshape window; the host's "Show weights on
        // map" is about the radar's badges only.
        const bool weightsShown = m_ShowRuneshapeWeights;

        for (size_t k = 0; k < m_RectRows.size(); ++k) {
            const RuneshapeRow& r = m_RuneshapeRows[m_RectRows[k]];
            const auto& rect = rects[chain + k];
            if (!rect.ok) continue;
            const float x = rect.x, y = rect.y, w = rect.w, h = rect.h;
            // Shown while the label's centre is inside the viewport.
            const float cx = x + w * 0.5f, cy = y + h * 0.5f;
            if (cx < clipX0 || cx > clipX1 || cy < clipY0 || cy > clipY1) continue;

            // The full configured size: the price draws in an open gap, not in a small cell.
            float fontSize = baseFontSize;
            float gap = fontSize * 0.4f;
            float rightEdge = x - gap;   // blocks stack right-to-left from the label

            if (r.total >= 0.001f) {
                PriceTag tag = MeasurePriceTag(r.total, fontSize,
                    m_ShowItemIcons ? r.iconPath : std::string());
                float labelX = rightEdge - tag.totalW;
                float labelY = y + (h - tag.totalH) * 0.5f;
                DrawPriceTag(dl, fontSize, labelX, labelY, tag, r.chaos);
                rightEdge = labelX - gap * 0.75f;
            }

            // The combination weight, left of the price block (or in its place on an unpriced row).
            if (weightsShown && r.hasWeight) {
                char wbuf[16];
                snprintf(wbuf, sizeof(wbuf), (r.weight > 0) ? "+%d" : "%d", r.weight);
                const ImU32 wcol = (r.weight > 0) ? IM_COL32(110, 235, 110, 255)
                                 : (r.weight < 0) ? IM_COL32(255, 110, 110, 255)
                                                  : IM_COL32(205, 205, 205, 255);
                const float ref   = ImGui::GetFontSize();
                const float scale = (ref > 0.0f) ? (fontSize / ref) : 1.0f;
                const ImVec2 ts0  = ImGui::CalcTextSize(wbuf);
                const float wW = ts0.x * scale, wH = ts0.y * scale;
                const float wx = rightEdge - wW;
                const float wy = y + (h - wH) * 0.5f;
                dl->AddRectFilled(ImVec2(wx - 2.0f, wy - 2.0f),
                                  ImVec2(wx + wW + 2.0f, wy + wH + 2.0f),
                                  IM_COL32(0, 0, 0, 200), 2.0f);
                dl->AddText(ImGui::GetFont(), fontSize, ImVec2(wx, wy), wcol, wbuf);
            }
        }
    }

    void LoadSettings() {
        m_SettingsFile.Load(DirectoryPath() / "config" / "settings.json",
                            [this](const std::string& text) { return ReadSettings(text); },
                            [this] { return SettingsText(); });
        if (const std::string problem = m_SettingsFile.TakeProblem(); !problem.empty())
            ctx()->Log.Warn(("[NinjaPricer] " + problem).c_str());
    }

    std::string SettingsText() const {
        nlohmann::json j;
        j["displayCurrency"] = static_cast<int>(m_DisplayCurrency);
        for (size_t i = 0; i < m_MinimumPrices.size(); ++i)
            j["minimumPrices"][kMinimumPriceKeys[i]] = m_MinimumPrices[i];
        j["textScale"] = m_TextScale;
        j["showGroundPrices"] = m_ShowGroundPrices;
        j["showInventoryPrices"] = m_ShowInventoryPrices;
        j["showOtherInventoryPrices"] = m_ShowOtherInventoryPrices;
        j["showRitualPrices"] = m_ShowRitualPrices;
        j["showNpcShopPrices"] = m_ShowNpcShopPrices;
        j["showItemContainerPrices"] = m_ShowItemContainerPrices;
        j["showRuneshapePrices"] = m_ShowRuneshapePrices;
        j["showRuneshapeWeights"] = m_ShowRuneshapeWeights;
        j["showItemIcons"] = m_ShowItemIcons;
        j["showRuneshapeWindow"] = m_ShowRuneshapeWindow;
        j["runeshapeWinX"] = m_RuneshapeWinX;
        j["runeshapeWinY"] = m_RuneshapeWinY;
        j["runeshapeWinAlpha"] = m_RuneshapeWinAlpha;
        j["runeshapeWinCollapsed"] = m_RuneshapeWinCollapsed;
        // Sorted: the same set always gives the same text, which is then not written again.
        std::vector<uint32_t> collapsed(m_RuneshapeCollapsed.begin(), m_RuneshapeCollapsed.end());
        std::sort(collapsed.begin(), collapsed.end());
        j["runeshapeCollapsed"] = collapsed;
        j["rsWinToggleHotkey"] = m_RuneshapeWinHotkey;
        j["rsWinHideOnHover"] = m_RuneshapeWinHideOnHover;
        j["rsWinPriceStyle"] = static_cast<int>(m_RuneshapeWinPriceStyle);
        j["rsWinShowColor"] = m_RsShowHdrColor;
        j["rsWinShowRunes"] = m_RsShowHdrRunes;
        j["rsWinShowBestReward"] = m_RsShowHdrBest;
        j["rsWinShowRewardIcon"] = m_RsShowRowIcon;
        j["rsWinShowRewardText"] = m_RsShowRowName;
        j["rsWinShowRewardQty"] = m_RsShowRowQty;
        j["rsWinShowRewardPrice"] = m_RsShowRowPrice;
        j["rsWinShowPropRunes"] = m_RsShowRowPropRunes;
        j["hideWhenUnfocused"] = m_HideWhenUnfocused;
        j["hideHotkey"] = m_HoldHotkey;
        j["holdHotkeyMode"] = static_cast<int>(m_HoldMode);
        j["uiPricePosition"] = static_cast<int>(m_UiPricePosition);
        j["groundPricePosition"] = static_cast<int>(m_GroundPricePosition);
        j["priceDisplayStyle"] = static_cast<int>(m_PriceDisplayStyle);
        j["scanIntervalMs"] = m_PerfScanIntervalMs;
        return j.dump(2);
    }

    // False when the text is no settings file (damaged). An absent or malformed key keeps its
    // default, and a number outside what the settings tab offers is brought back into it.
    bool ReadSettings(const std::string& text) {
        const nlohmann::json j = nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (!j.is_object()) return false;

        if (j.contains("displayCurrency") && j["displayCurrency"].is_number_integer()) {
            const double currency = j["displayCurrency"].get<double>();
            m_DisplayCurrency = (currency >= 0.0 && currency <= 2.0)
                ? static_cast<DisplayCurrency>(static_cast<int>(currency)) : DisplayCurrency::Divine;
        }
        m_MinimumPrices.fill(0.0f);
        if (j.contains("minimumPrices") && j["minimumPrices"].is_object()) {
            const auto& minimums = j["minimumPrices"];
            for (size_t i = 0; i < m_MinimumPrices.size(); ++i) {
                const auto value = minimums.find(kMinimumPriceKeys[i]);
                if (value == minimums.end() || !value->is_number()) continue;
                const double minimum = value->get<double>();
                if (std::isfinite(minimum) && minimum >= 0.0 &&
                    minimum <= (std::numeric_limits<float>::max)())
                    m_MinimumPrices[i] = static_cast<float>(minimum);
            }
        }
        if (j.contains("textScale") && j["textScale"].is_number())
            m_TextScale = std::clamp(j["textScale"].get<float>(), 0.5f, 2.0f);
        if (j.contains("showGroundPrices") && j["showGroundPrices"].is_boolean())
            m_ShowGroundPrices = j["showGroundPrices"].get<bool>();
        if (j.contains("showInventoryPrices") && j["showInventoryPrices"].is_boolean())
            m_ShowInventoryPrices = j["showInventoryPrices"].get<bool>();
        if (j.contains("showOtherInventoryPrices") &&
            j["showOtherInventoryPrices"].is_boolean())
            m_ShowOtherInventoryPrices = j["showOtherInventoryPrices"].get<bool>();
        if (j.contains("showRitualPrices") && j["showRitualPrices"].is_boolean())
            m_ShowRitualPrices = j["showRitualPrices"].get<bool>();
        if (j.contains("showNpcShopPrices") && j["showNpcShopPrices"].is_boolean())
            m_ShowNpcShopPrices = j["showNpcShopPrices"].get<bool>();
        if (j.contains("showItemContainerPrices") && j["showItemContainerPrices"].is_boolean())
            m_ShowItemContainerPrices = j["showItemContainerPrices"].get<bool>();
        if (j.contains("showRuneshapePrices") && j["showRuneshapePrices"].is_boolean())
            m_ShowRuneshapePrices = j["showRuneshapePrices"].get<bool>();
        if (j.contains("showRuneshapeWeights") && j["showRuneshapeWeights"].is_boolean())
            m_ShowRuneshapeWeights = j["showRuneshapeWeights"].get<bool>();
        if (j.contains("showItemIcons") && j["showItemIcons"].is_boolean())
            m_ShowItemIcons = j["showItemIcons"].get<bool>();
        if (j.contains("showRuneshapeWindow") && j["showRuneshapeWindow"].is_boolean())
            m_ShowRuneshapeWindow = j["showRuneshapeWindow"].get<bool>();
        if (j.contains("runeshapeWinX") && j["runeshapeWinX"].is_number())
            m_RuneshapeWinX = j["runeshapeWinX"].get<float>();
        if (j.contains("runeshapeWinY") && j["runeshapeWinY"].is_number())
            m_RuneshapeWinY = j["runeshapeWinY"].get<float>();
        if (j.contains("runeshapeWinAlpha") && j["runeshapeWinAlpha"].is_number())
            m_RuneshapeWinAlpha = std::clamp(j["runeshapeWinAlpha"].get<float>(), 0.1f, 1.0f);
        if (j.contains("runeshapeWinCollapsed") && j["runeshapeWinCollapsed"].is_boolean())
            m_RuneshapeWinCollapsed = j["runeshapeWinCollapsed"].get<bool>();
        if (j.contains("runeshapeCollapsed") && j["runeshapeCollapsed"].is_array()) { m_RuneshapeCollapsed.clear(); for (auto& c : j["runeshapeCollapsed"]) if (c.is_number_unsigned()) m_RuneshapeCollapsed.insert(c.get<uint32_t>()); }
        if (j.contains("rsWinToggleHotkey") && j["rsWinToggleHotkey"].is_number_integer())
            m_RuneshapeWinHotkey = SavedHotkey(j["rsWinToggleHotkey"]);
        if (j.contains("rsWinHideOnHover") && j["rsWinHideOnHover"].is_boolean())
            m_RuneshapeWinHideOnHover = j["rsWinHideOnHover"].get<bool>();
        if (j.contains("rsWinPriceStyle") && j["rsWinPriceStyle"].is_number_integer())
            m_RuneshapeWinPriceStyle = static_cast<PriceDisplayStyle>(
                std::clamp(j["rsWinPriceStyle"].get<int>(), 0, 1));
        if (j.contains("rsWinShowColor") && j["rsWinShowColor"].is_boolean())
            m_RsShowHdrColor = j["rsWinShowColor"].get<bool>();
        if (j.contains("rsWinShowRunes") && j["rsWinShowRunes"].is_boolean())
            m_RsShowHdrRunes = j["rsWinShowRunes"].get<bool>();
        if (j.contains("rsWinShowBestReward") && j["rsWinShowBestReward"].is_boolean())
            m_RsShowHdrBest = j["rsWinShowBestReward"].get<bool>();
        if (j.contains("rsWinShowRewardIcon") && j["rsWinShowRewardIcon"].is_boolean())
            m_RsShowRowIcon = j["rsWinShowRewardIcon"].get<bool>();
        if (j.contains("rsWinShowRewardText") && j["rsWinShowRewardText"].is_boolean())
            m_RsShowRowName = j["rsWinShowRewardText"].get<bool>();
        if (j.contains("rsWinShowRewardQty") && j["rsWinShowRewardQty"].is_boolean())
            m_RsShowRowQty = j["rsWinShowRewardQty"].get<bool>();
        if (j.contains("rsWinShowRewardPrice") && j["rsWinShowRewardPrice"].is_boolean())
            m_RsShowRowPrice = j["rsWinShowRewardPrice"].get<bool>();
        if (j.contains("rsWinShowPropRunes") && j["rsWinShowPropRunes"].is_boolean())
            m_RsShowRowPropRunes = j["rsWinShowPropRunes"].get<bool>();
        if (j.contains("hideWhenUnfocused") && j["hideWhenUnfocused"].is_boolean())
            m_HideWhenUnfocused = j["hideWhenUnfocused"].get<bool>();
        if (j.contains("hideHotkey") && j["hideHotkey"].is_number_integer())
            m_HoldHotkey = SavedHotkey(j["hideHotkey"]);
        // Any value but 1 (show while held) means hide while held.
        if (j.contains("holdHotkeyMode") && j["holdHotkeyMode"].is_number_integer())
            m_HoldMode = j["holdHotkeyMode"].get<int>() == static_cast<int>(HoldKeyMode::ShowWhileHeld)
                ? HoldKeyMode::ShowWhileHeld : HoldKeyMode::HideWhileHeld;
        if (j.contains("uiPricePosition") && j["uiPricePosition"].is_number_integer())
            m_UiPricePosition = static_cast<UiPricePosition>(
                std::clamp(j["uiPricePosition"].get<int>(), 0, 3));
        if (j.contains("groundPricePosition") &&
            j["groundPricePosition"].is_number_integer())
            m_GroundPricePosition = static_cast<GroundPricePosition>(
                std::clamp(j["groundPricePosition"].get<int>(), 0, 3));
        if (j.contains("priceDisplayStyle") && j["priceDisplayStyle"].is_number_integer())
            m_PriceDisplayStyle = static_cast<PriceDisplayStyle>(
                std::clamp(j["priceDisplayStyle"].get<int>(), 0, 1));
        if (j.contains("scanIntervalMs") && j["scanIntervalMs"].is_number_integer())
            m_PerfScanIntervalMs = std::clamp(j["scanIntervalMs"].get<int>(), 50, 2000);
        return true;
    }

    // A saved virtual-key code; 0 (unbound) for anything GetAsyncKeyState has no key for.
    static int SavedHotkey(const nlohmann::json& value) {
        const int vk = value.get<int>();
        return vk > 0 && vk <= 0xFE ? vk : 0;
    }

    SettingsFile m_SettingsFile;
    DisplayCurrency m_DisplayCurrency = DisplayCurrency::Divine;
    std::array<float, 3> m_MinimumPrices{};
    PriceDisplayStyle m_PriceDisplayStyle = PriceDisplayStyle::Image;
    float m_TextScale = 1.0f;
    bool m_ShowGroundPrices = true;
    bool m_ShowInventoryPrices = false;
    bool m_ShowOtherInventoryPrices = false;
    bool m_ShowRitualPrices = true;           // the Ritual "Favours" shop
    bool m_ShowNpcShopPrices = true;          // the "Buy or Sell" window of NPC shops
    bool m_ShowItemContainerPrices = true;    // a chest's item window (War Spoils)
    bool m_ShowRuneshapePrices = true;        // the prices on the Runeshape Combinations panel
    bool m_ShowRuneshapeWeights = true;       // the rune weight of each combination
    bool m_ShowItemIcons = true;              // the item's icon left of its price
    bool m_HideWhenUnfocused = true;
    int m_HoldHotkey = 0;   // VK of the hold hotkey ("hideHotkey" in the file); 0 = unbound
    HoldKeyMode m_HoldMode = HoldKeyMode::HideWhileHeld;
    UiPricePosition m_UiPricePosition = UiPricePosition::BottomRight;
    GroundPricePosition m_GroundPricePosition = GroundPricePosition::Top;

    // The last rates, for the price colours (GetPriceColorLocal) and the Runeshape window while GetRates()
    // has none.
    float m_CachedDivineInChaos   = 1.0f;
    float m_CachedExaltedInChaos  = 0.0f;

    // A periodic job paced from the END of its last run and never run on two frames in a row: a run slower
    // than its interval, or a frame longer than it, cannot turn the job into work on every frame.
    class PacedJob {
    public:
        bool Due(uint64_t frame, std::chrono::steady_clock::time_point now,
                 std::chrono::milliseconds interval) const {
            if (!m_Ran) return true;
            if (frame <= m_Frame + 1) return false;   // never on the frame right after a run
            return now - m_End >= interval;
        }
        void Done(uint64_t frame) {   // called after the work: the interval counts from here
            m_Ran = true;
            m_Frame = frame;
            m_End = std::chrono::steady_clock::now();
        }
        void Reset() { m_Ran = false; }   // its inputs changed (area, prices): due at once
        bool Ran() const { return m_Ran; }
        uint64_t Frame() const { return m_Frame; }
        std::chrono::steady_clock::time_point End() const { return m_End; }
    private:
        bool m_Ran = false;
        uint64_t m_Frame = 0;
        std::chrono::steady_clock::time_point m_End{};
    };

    // What one DrawUI did: the self-guard's log line (LogSlowFrame) names it.
    struct FrameStats {
        int nameReads = 0;        // item names read from the game (inventory and ground)
        int rarityReads = 0;      // rarities read from the game (the unique-category guard)
        int priceLookups = 0;     // items priced by the host (memo misses)
        int itemResolves = 0;     // drawn inventory items priced in this frame (TakeResolveBudget)
        double resolveMs = 0.0;   // ... and the time they took
        int pendingItems = 0;     // drawn items left to a later frame by that budget
        int groundItems = 0;      // items on the ground the scan of this frame saw
        int groundResolved = 0;   // ... resolved by it
        int groundWaiting = 0;    // ... left to the next scans by its budget
        int textureLoads = 0;     // item icons loaded from disk
        int iconRetries = 0;      // prices asked again for an icon that was not on disk (IconDue)
        double iconRetryMs = 0.0; // ... and the time they took
        int uiNodes = 0;          // UI elements the Runeshape panel search walked
        int drawnGrids = 0;
        int drawnItems = 0;
    };
    enum Section {
        kSecGroundScan, kSecGroundDraw, kSecInvRead, kSecInvDraw,
        kSecRuneshapeScan, kSecRuneshapePanel, kSecRuneshapeWindow, kSecCount
    };
    static constexpr const char* kSectionNames[kSecCount] = {
        "ground item scan", "ground item prices", "inventory read", "inventory and stash prices",
        "Runeshape panel scan", "Runeshape panel prices", "Runeshape window",
    };
    static constexpr double kSlowFrameMs = 40.0;       // the guard's budget; below the host watchdog's 50 ms
    static constexpr int kSlowFramesToGuard = 10;      // frames in a row over it
    static constexpr int kFastFramesToRelax = 30;      // frames in a row under it to end the guard
    static constexpr int kGuardIntervalFactor = 4;     // scan and read intervals while guarding
    static constexpr auto kSlowWarnEvery = std::chrono::seconds(60);
    // Pricing drawn items the memo does not hold, per frame.
    static constexpr int kResolvesPerFrame = 64;
    static constexpr double kResolveBudgetMs = 4.0;
    // Resolving new items on the ground, per scan; a nameless one waits up to this between tries.
    static constexpr int kGroundResolvesPerScan = 64;
    static constexpr double kGroundResolveBudgetMs = 4.0;
    static constexpr int kGroundNameRetryMaxMs = 4000;
    static constexpr int kGroundReadRetries = 6;   // about 4 s in all (ResolveGroundItem)
    static constexpr int kTextureLoadsPerFrame = 2;
    static constexpr size_t kItemMemoCap = 4096;
    // A price found without its icon asks for it again (IconDue); a host without a price
    // revision drops every price on this interval (its safety flush).
    static constexpr auto kIconRetryInterval = std::chrono::milliseconds(NINJA_PRICER_ICON_RETRY_MS);
    static constexpr int kIconRetriesPerFrame = 32;
    static constexpr double kIconRetryBudgetMs = 2.0;
    static constexpr auto kSafetyFlushInterval = std::chrono::milliseconds(NINJA_PRICER_SAFETY_FLUSH_MS);
    // The Runeshape panel search: elements per frame and in all (RuneshapeWalk).
    static constexpr int kUiWalkNodesPerFrame = 1000;
    static constexpr double kUiWalkBudgetMs = 4.0;
    static constexpr int kTitleWalkNodes = 40000;
    static constexpr int kRecipeWalkNodes = 8000;

    uint64_t m_FrameIndex = 0;   // DrawUI calls
    std::chrono::steady_clock::time_point m_FrameNow{};   // when this DrawUI began
    FrameStats m_Frame;
    std::array<double, kSecCount> m_SectionMs{};
    int  m_SlowRun = 0;
    int  m_FastRun = 0;
    bool m_Guarding = false;
    bool m_SlowWarned = false;
    std::chrono::steady_clock::time_point m_LastSlowWarn{};
    PacedJob m_GroundScan, m_InvRequest, m_InvRead, m_RuneshapeScan, m_RuneshapeDiscover;
    PacedJob m_InvShown;   // the last frame that handled the inventories (InventoryReadOutdated)

    std::unordered_map<uint32_t, std::string> m_NameCache;
    uint64_t m_LastAreaChange = 0;
    // The price tags on the ground: made by RebuildGroundTags after a scan, drawn on every frame by
    // DrawGroundTags.
    struct GroundTag { float wx, wy, wz; float displayValue; float chaos; std::string iconPath; };
    std::vector<GroundTag> m_GroundTags;
    bool m_GroundTagsDirty = false;   // RefreshDisplay: rebuild the tags without a scan
    std::unordered_map<uintptr_t, GroundResolve> m_GroundResolveCache;
    uint32_t m_GroundScanEpoch = 0;
    // What the last ground scan did (the slow-frame warning: most frames run no scan).
    struct GroundScanStats { uint64_t frame = 0; int items = 0, resolved = 0, waiting = 0; };
    GroundScanStats m_LastGroundScan;
    std::vector<GroundWork> m_GroundWork;   // ScanGroundItems' items to resolve, in its order

    // The last inventory read, drawn on every frame.
    std::vector<PluginSDK::Inventory> m_CachedInventories;
    // Names read from the game for items the snapshot had none for (GetItemLookupName), until the next
    // inventory read.
    std::unordered_map<uintptr_t, std::string> m_LiveNames;

    // Prices by name (CachedLookupPrice), found or not.
    struct CachedPrice {
        PluginSDK::PriceResult price;
        std::chrono::steady_clock::time_point iconRetryAt;   // IconDue
    };
    std::unordered_map<std::string, CachedPrice> m_PriceCache;
    std::unordered_map<uintptr_t, ItemMemo> m_ItemMemo;   // per item address (ItemMemo)
    ItemMemo m_NoAddressMemo;                             // DrawnItemPrice for an item without an address
    uint64_t m_LastPendingFrame = 0;                      // the last frame that left an item without a price
    // Runeshape panel texts (RefreshRuneshapeTexts): title and label template candidates.
    std::vector<std::string> m_RsTitles, m_RsTemplates;
    std::chrono::steady_clock::time_point m_RsTextsAt{};
    uint64_t m_RsTextsLanguage = 0;
    uint64_t m_PriceRevisionSeen = 0;
    float m_PriceCacheDivineSeen  = 0.0f;
    float m_PriceCacheExaltedSeen = 0.0f;
    std::chrono::steady_clock::time_point m_LastPriceCacheFlush;

    // Timings of the Debug tab, in ms, with their peaks (DrawPerfSection). The scan call and the read
    // change on a scan tick only, the rest on every frame.

    // How long after the Scan() request its result is read: about one cycle of the host's worker.
    static constexpr int kInvReadDelayMs = 60;
    // The scan interval while no read has shown a drawn grid for kInvGridLatchMs.
    static constexpr int kInvIdleScanIntervalMs = 250;
    static constexpr int kInvGridLatchMs = 1000;
    static constexpr int kInvPausedMs = 2000;   // InventoryReadOutdated
    // The host keeps reading the NPC shop for 5 s after a request for it.
    static constexpr int kNpcShopRequestMs = 1000;
    std::chrono::steady_clock::time_point m_LastNpcShopRequest;
    int    m_PerfScanIntervalMs = 100;    // the interval of the inventory and ground scans (settings)
    bool   m_InvReadPending = false;      // a Scan() was requested; result not yet read
    std::chrono::steady_clock::time_point m_LastValidGridRead;   // last read with a grid IsDrawnInventory accepts
    double m_PerfScanCallMs = 0.0;
    double m_PerfGetAllMs = 0.0;
    double m_PerfDrawInvMs = 0.0;
    double m_PerfGroundMs = 0.0;
    double m_PerfLookupMs = 0.0;          // this frame, all draw paths
    double m_PerfPeakScanCallMs = 0.0;
    double m_PerfPeakGetAllMs = 0.0;
    double m_PerfPeakDrawInvMs = 0.0;
    double m_PerfPeakGroundMs = 0.0;
    double m_PerfPeakLookupMs = 0.0;
    int    m_PerfLookupExact = 0;         // this frame
    int    m_PerfLookupMiss = 0;
    int    m_PerfCachedInvCount = 0;
    int    m_PerfCachedItemCount = 0;

    static constexpr int kDebugCopyMs = 500;
    DebugCopy m_Debug;   // what the open Debug tab shows (RefreshDebugCopy); empty while it is closed

    // ---- Runeshape movable window ----
    bool  m_ShowRuneshapeWindow = true;
    // Position and collapse state from before POEFixer 366: they seed the host's window store once
    // (InfoWindowOptions::legacyPos / legacyCollapsed) and place the window on an older host. Loaded and
    // saved unchanged.
    float m_RuneshapeWinX = 100.0f;
    float m_RuneshapeWinY = 100.0f;
    float m_RuneshapeWinAlpha = 0.85f;
    bool  m_RuneshapeWinCollapsed = false;
    bool  m_OverlayInputWanted = false;   // this frame drew the window in the game (DrawUI)
    // The window was drawn out of the game last frame (gear -> Game overlay mode off). Read before the
    // window: hide-on-hover and the overlay-input wish are in-game only.
    bool  m_RuneshapeWinDetached = false;
    std::unordered_set<uint32_t> m_RuneshapeCollapsed; // collapsed entries, by Runeshape colour (saved)

    // The window's advanced settings (Overlay Toggles -> the tree under "Runeshape window").
    int   m_RuneshapeWinHotkey = 0;              // VK toggling the window; 0 = unbound
    bool  m_RuneshapeWinHotkeyWasDown = false;   // not saved
    bool  m_RuneshapeWinHideOnHover = false;     // hide while hovered (never while the menu is open)
    PriceDisplayStyle m_RuneshapeWinPriceStyle = PriceDisplayStyle::Image; // shared: reward rows + header best reward
    bool  m_RsShowHdrColor  = true;              // header: colored square
    bool  m_RsShowHdrRunes  = true;              // header: rune-socket strip (+ propagation crowns)
    bool  m_RsShowHdrBest   = true;              // header: best-reward price
    bool  m_RsShowRowIcon   = true;              // rows: reward item icon
    bool  m_RsShowRowName   = true;              // rows: reward name
    bool  m_RsShowRowQty    = true;              // rows: xN quantity
    bool  m_RsShowRowPrice  = true;              // rows: price
    bool  m_RsShowRowPropRunes = true;           // rows: propagating (yellow-glow) runes
    // The window's rectangle in the game, for hide-on-hover; kept while the window is hidden by it
    // (DrawRuneshapeWindow).
    ImVec2 m_RuneshapeWinRectMin = ImVec2(0.0f, 0.0f);
    ImVec2 m_RuneshapeWinRectMax = ImVec2(0.0f, 0.0f);
    bool   m_RuneshapeWinRectValid = false;

    // ---- Runeshape Combinations panel ---- The list of recipe rows of the open panel; 0: not found
    // (FindRuneshapeRowList).
    uintptr_t m_RuneshapeListAddr = 0;
    uintptr_t m_RuneshapeWindowAddr = 0;   // the panel's window: its own visible bit says open or closed
    RuneshapeWalk m_RsWalk;                // the panel search in progress (FindRuneshapeRowList)
    // The list and its ancestors up to the window (at most 8), taken with the rows (ScanRuneshapeRows): the
    // draw clips to their intersection.
    std::vector<uintptr_t> m_RuneshapeClipChain;
    std::vector<uintptr_t> m_RectAddrs;     // DrawRuneshapeOverlay's batch
    std::vector<size_t> m_RectRows;         // ... the rows it draws

    // One row of the panel with something to draw. Rebuilt on the 400 ms tick; its geometry is read when it
    // is drawn.
    struct RuneshapeRow {
        uintptr_t rowAddr = 0;      // recipe-row element (own visible bit)
        uintptr_t labelAddr = 0;    // reward-label child (price anchor rect)
        float total = 0;            // display-currency value (unit * qty)
        float chaos = 0;            // chaos value (unit * qty), for color
        std::string iconPath;
        // The rune weight of the row's combination, only when its match is unambiguous.
        int  weight = 0;
        bool hasWeight = false;
    };
    std::vector<RuneshapeRow> m_RuneshapeRows;

    // The binding a hotkey row is capturing (one at a time across all rows); null when idle.
    int* m_CaptureTarget = nullptr;
    uint64_t m_CaptureRowDrawnAt = 0;   // GetTickCount64 of the waiting row's last frame (CaptureActive)
    bool m_CaptureInFront = false;      // a window of this process was in front while it waited (CaptureLostFocus)
    NinjaPricerHotkeys::KeyState m_CaptureIgnoredDown{};

    // Currency icons by DisplayCurrency, loaded when first drawn (LoadCurrencyTexture), released on
    // disable.
    CurrencyTex m_CurrencyTex[3];
    bool        m_CurrencyTexTried[3] = { false, false, false };
};

extern "C" PLUGIN_API PluginSDK::Plugin* CreatePlugin() {
    return new NinjaPricerPlugin();
}

extern "C" PLUGIN_API void DestroyPlugin(PluginSDK::Plugin* plugin) {
    delete plugin;
}

// Plugin info: the host checks it before CreatePlugin; the publish tool reads it.
POEFIXER_PLUGIN_INFO(
    "NinjaPricer",
    "Ninja Pricer",
    "1.1.2",
    "POEFixer",
    "Shows item prices on dropped items, in your inventory and stash, in the Ritual shop, in NPC shops, in reward chests and on Runeshape rewards.")
