#include "snappin/common.h"

#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <variant>

namespace snappin {

namespace {

// Minimal hand-written JSON AST (RFC 8259 subset sufficient for config persistence).
struct JsonValue {
    using Object = std::map<std::string, JsonValue>;
    using Array = std::vector<JsonValue>;
    using Storage = std::variant<std::nullptr_t, bool, double, std::string, Array, Object>;
    Storage data = nullptr;

    bool is_object() const noexcept { return std::holds_alternative<Object>(data); }
    bool is_string() const noexcept { return std::holds_alternative<std::string>(data); }
    bool is_bool() const noexcept { return std::holds_alternative<bool>(data); }
    bool is_number() const noexcept { return std::holds_alternative<double>(data); }

    const Object* as_object() const noexcept { return std::get_if<Object>(&data); }
    const std::string* as_string() const noexcept { return std::get_if<std::string>(&data); }
    const bool* as_bool() const noexcept { return std::get_if<bool>(&data); }
    const double* as_number() const noexcept { return std::get_if<double>(&data); }
};

void EscapeJsonString(const std::string& in, std::string& out) {
    out.push_back('"');
    for (unsigned char c : in) {
        switch (c) {
        case '"':  out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\f': out += "\\f"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (c < 0x20) {
                char buf[8]{};
                sprintf_s(buf, "\\u%04x", c);
                out += buf;
            } else {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    out.push_back('"');
}

void AppendUtf8FromCodepoint(uint32_t cp, std::string& out) {
    if (cp <= 0x7Fu) {
        out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
        out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
        out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
        out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
}

class JsonParser {
public:
    explicit JsonParser(const std::string& s) : s_(s) {}

    bool Parse(JsonValue& out) {
        SkipWs();
        if (!ParseValue(out)) return false;
        SkipWs();
        return pos_ == s_.size();
    }

private:
    void SkipWs() {
        while (pos_ < s_.size()) {
            const char c = s_[pos_];
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    bool ParseHex4(uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(c - 'A' + 10);
            else return false;
        }
        out = v;
        return true;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                const char esc = s_[pos_++];
                switch (esc) {
                case '"':  out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/':  out.push_back('/'); break;
                case 'b':  out.push_back('\b'); break;
                case 'f':  out.push_back('\f'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                case 't':  out.push_back('\t'); break;
                case 'u': {
                    uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    if (cp >= 0xD800u && cp <= 0xDBFFu) {
                        if (pos_ + 2 <= s_.size() && s_[pos_] == '\\' && s_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            uint32_t low = 0;
                            if (!ParseHex4(low) || low < 0xDC00u || low > 0xDFFFu) return false;
                            cp = 0x10000u + (((cp - 0xD800u) << 10) | (low - 0xDC00u));
                        } else {
                            return false;
                        }
                    }
                    AppendUtf8FromCodepoint(cp, out);
                    break;
                }
                default:
                    return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseNumber(double& out) {
        const size_t start = pos_;
        if (pos_ < s_.size() && s_[pos_] == '-') ++pos_;
        if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
            if (pos_ >= s_.size() || !std::isdigit(static_cast<unsigned char>(s_[pos_]))) return false;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) ++pos_;
        }
        const std::string token = s_.substr(start, pos_ - start);
        char* endp = nullptr;
        out = std::strtod(token.c_str(), &endp);
        return endp != token.c_str();
    }

    bool ParseObject(JsonValue::Object& out) {
        if (pos_ >= s_.size() || s_[pos_] != '{') return false;
        ++pos_;
        SkipWs();
        out.clear();
        if (pos_ < s_.size() && s_[pos_] == '}') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            SkipWs();
            std::string key;
            if (!ParseString(key)) return false;
            SkipWs();
            if (pos_ >= s_.size() || s_[pos_] != ':') return false;
            ++pos_;
            SkipWs();
            JsonValue val;
            if (!ParseValue(val)) return false;
            out[std::move(key)] = std::move(val);
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseArray(JsonValue::Array& out) {
        if (pos_ >= s_.size() || s_[pos_] != '[') return false;
        ++pos_;
        SkipWs();
        out.clear();
        if (pos_ < s_.size() && s_[pos_] == ']') {
            ++pos_;
            return true;
        }
        while (pos_ < s_.size()) {
            SkipWs();
            JsonValue val;
            if (!ParseValue(val)) return false;
            out.push_back(std::move(val));
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ',') {
                ++pos_;
                continue;
            }
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            return false;
        }
        return false;
    }

    bool ParseValue(JsonValue& out) {
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '{') {
            JsonValue::Object obj;
            if (!ParseObject(obj)) return false;
            out.data = std::move(obj);
            return true;
        }
        if (c == '[') {
            JsonValue::Array arr;
            if (!ParseArray(arr)) return false;
            out.data = std::move(arr);
            return true;
        }
        if (c == '"') {
            std::string str;
            if (!ParseString(str)) return false;
            out.data = std::move(str);
            return true;
        }
        if (s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out.data = true;
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out.data = false;
            return true;
        }
        if (s_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out.data = nullptr;
            return true;
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c))) {
            double num = 0.0;
            if (!ParseNumber(num)) return false;
            out.data = num;
            return true;
        }
        return false;
    }

    const std::string& s_;
    size_t pos_ = 0;
};

void ReadBool(const JsonValue::Object& obj, const char* key, bool& dst) {
    if (auto it = obj.find(key); it != obj.end() && it->second.is_bool()) {
        dst = *it->second.as_bool();
    }
}

void ReadInt(const JsonValue::Object& obj, const char* key, int32_t& dst) {
    if (auto it = obj.find(key); it != obj.end() && it->second.is_number()) {
        dst = static_cast<int32_t>(std::llround(*it->second.as_number()));
    }
}

void ReadUInt(const JsonValue::Object& obj, const char* key, uint32_t& dst) {
    if (auto it = obj.find(key); it != obj.end() && it->second.is_number()) {
        const double v = *it->second.as_number();
        dst = v >= 0.0 ? static_cast<uint32_t>(std::llround(v)) : 0u;
    }
}

void ReadFloat(const JsonValue::Object& obj, const char* key, float& dst) {
    if (auto it = obj.find(key); it != obj.end() && it->second.is_number()) {
        dst = static_cast<float>(*it->second.as_number());
    }
}

void ReadWString(const JsonValue::Object& obj, const char* key, std::wstring& dst) {
    if (auto it = obj.find(key); it != obj.end() && it->second.is_string()) {
        dst = PathUtil::Utf8ToWide(*it->second.as_string());
    }
}

void ReadHotKey(const JsonValue::Object& parent, const char* key, HotKeyConfig& hk) {
    auto it = parent.find(key);
    if (it == parent.end() || !it->second.is_object()) return;
    const auto* obj = it->second.as_object();
    ReadUInt(*obj, "modifiers", hk.modifiers);
    ReadUInt(*obj, "vk", hk.vk);
    ReadBool(*obj, "enabled", hk.enabled);
}

void ReadColor(const JsonValue::Object& parent, const char* key, ColorRgba& c) {
    auto it = parent.find(key);
    if (it == parent.end() || !it->second.is_object()) return;
    const auto* obj = it->second.as_object();
    int32_t r = c.r, g = c.g, b = c.b, a = c.a;
    ReadInt(*obj, "r", r);
    ReadInt(*obj, "g", g);
    ReadInt(*obj, "b", b);
    ReadInt(*obj, "a", a);
    c.r = static_cast<uint8_t>(std::clamp(r, 0, 255));
    c.g = static_cast<uint8_t>(std::clamp(g, 0, 255));
    c.b = static_cast<uint8_t>(std::clamp(b, 0, 255));
    c.a = static_cast<uint8_t>(std::clamp(a, 0, 255));
}

void WriteHotKey(std::ostringstream& os, const char* name, const HotKeyConfig& hk, bool trailing_comma) {
    os << "    \"" << name << "\": { \"modifiers\": " << hk.modifiers
       << ", \"vk\": " << hk.vk
       << ", \"enabled\": " << (hk.enabled ? "true" : "false")
       << " }" << (trailing_comma ? "," : "") << "\n";
}

void WriteColor(std::ostringstream& os, const char* name, const ColorRgba& c, bool trailing_comma) {
    os << "    \"" << name << "\": { \"r\": " << static_cast<int>(c.r)
       << ", \"g\": " << static_cast<int>(c.g)
       << ", \"b\": " << static_cast<int>(c.b)
       << ", \"a\": " << static_cast<int>(c.a)
       << " }" << (trailing_comma ? "," : "") << "\n";
}

void WriteQuoted(std::ostringstream& os, const char* key, const std::wstring& val, bool trailing_comma = true) {
    std::string esc;
    EscapeJsonString(PathUtil::WideToUtf8(val), esc);
    os << "  \"" << key << "\": " << esc << (trailing_comma ? "," : "") << "\n";
}

} // namespace

std::wstring ConfigStore::GetExeDirectory() {
    wchar_t buf[MAX_PATH * 2]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (len == 0) return L".";
    return std::filesystem::path(std::wstring(buf, len)).parent_path().wstring();
}

std::wstring ConfigStore::ResolveConfigPath() {
    // Portable mode: if config.json sits next to SnapPin.exe, prefer it.
    const std::filesystem::path portable = std::filesystem::path(GetExeDirectory()) / L"config.json";
    std::error_code ec;
    if (std::filesystem::exists(portable, ec) && std::filesystem::is_regular_file(portable, ec)) {
        return portable.wstring();
    }

    PWSTR appdata = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &appdata)) && appdata) {
        const std::filesystem::path dir = std::filesystem::path(appdata) / L"SnapPin";
        CoTaskMemFree(appdata);
        return (dir / L"config.json").wstring();
    }
    return portable.wstring();
}

std::wstring ConfigStore::GetDefaultSaveDir() {
    PWSTR pics = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics)) && pics) {
        const std::filesystem::path dir = std::filesystem::path(pics) / L"SnapPin";
        CoTaskMemFree(pics);
        return dir.wstring();
    }
    return (std::filesystem::path(GetExeDirectory()) / L"Captures").wstring();
}

std::string ConfigStore::SerializeToJson(const AppConfig& config) {
    std::ostringstream os;
    os << "{\n";
    os << "  \"hotkeys\": {\n";
    WriteHotKey(os, "capture", config.hk_capture, true);
    WriteHotKey(os, "pin_clipboard", config.hk_pin_clipboard, true);
    WriteHotKey(os, "ocr", config.hk_ocr, true);
    WriteHotKey(os, "scroll", config.hk_scroll, true);
    WriteHotKey(os, "record", config.hk_record, true);
    WriteHotKey(os, "toggle_pins", config.hk_toggle_pins, true);
    WriteHotKey(os, "quick_save", config.hk_quick_save, false);
    os << "  },\n";

    WriteQuoted(os, "save_dir", config.save_dir);
    WriteQuoted(os, "image_format", config.image_format);
    os << "  \"jpg_quality\": " << config.jpg_quality << ",\n";
    os << "  \"auto_copy_on_save\": " << (config.auto_copy_on_save ? "true" : "false") << ",\n";
    os << "  \"show_notifications\": " << (config.show_notifications ? "true" : "false") << ",\n";

    os << "  \"capture_cursor\": " << (config.capture_cursor ? "true" : "false") << ",\n";
    os << "  \"capture_window_elements\": " << (config.capture_window_elements ? "true" : "false") << ",\n";
    os << "  \"copy_transparent_png_format\": " << (config.copy_transparent_png_format ? "true" : "false") << ",\n";
    os << "  \"default_delay_sec\": " << config.default_delay_sec << ",\n";
    os << "  \"default_corner_radius\": " << config.default_corner_radius << ",\n";

    os << "  \"record_fps\": " << config.record_fps << ",\n";
    WriteQuoted(os, "record_format", config.record_format);
    os << "  \"record_cursor\": " << (config.record_cursor ? "true" : "false") << ",\n";
    os << "  \"record_show_clicks\": " << (config.record_show_clicks ? "true" : "false") << ",\n";

    os << "  \"autostart\": " << (config.autostart ? "true" : "false") << ",\n";
    os << "  \"close_to_tray\": " << (config.close_to_tray ? "true" : "false") << ",\n";
    WriteQuoted(os, "language", config.language);

    const auto& b = config.beautify;
    os << "  \"beautify\": {\n";
    os << "    \"enabled\": " << (b.enabled ? "true" : "false") << ",\n";
    os << "    \"rounded_corners\": " << (b.rounded_corners ? "true" : "false") << ",\n";
    os << "    \"corner_radius\": " << b.corner_radius << ",\n";
    os << "    \"padding\": " << b.padding << ",\n";
    os << "    \"transparent_background\": " << (b.transparent_background ? "true" : "false") << ",\n";
    os << "    \"use_gradient\": " << (b.use_gradient ? "true" : "false") << ",\n";
    WriteColor(os, "bg_color_start", b.bg_color_start, true);
    WriteColor(os, "bg_color_end", b.bg_color_end, true);
    os << "    \"gradient_angle_deg\": " << b.gradient_angle_deg << ",\n";
    os << "    \"shadow_enabled\": " << (b.shadow_enabled ? "true" : "false") << ",\n";
    os << "    \"shadow_blur\": " << b.shadow_blur << ",\n";
    os << "    \"shadow_offset_x\": " << b.shadow_offset_x << ",\n";
    os << "    \"shadow_offset_y\": " << b.shadow_offset_y << ",\n";
    WriteColor(os, "shadow_color", b.shadow_color, false);
    os << "  }\n";
    os << "}\n";
    return os.str();
}

bool ConfigStore::DeserializeFromJson(const std::string& json, AppConfig& out_config, std::wstring* err) {
    JsonValue root;
    JsonParser parser(json);
    if (!parser.Parse(root) || !root.is_object()) {
        if (err) *err = L"配置文件 JSON 格式无效。";
        return false;
    }

    AppConfig cfg = AppConfig::MakeDefault();
    const auto& obj = *root.as_object();

    if (auto it = obj.find("hotkeys"); it != obj.end() && it->second.is_object()) {
        const auto& hks = *it->second.as_object();
        ReadHotKey(hks, "capture", cfg.hk_capture);
        ReadHotKey(hks, "pin_clipboard", cfg.hk_pin_clipboard);
        ReadHotKey(hks, "ocr", cfg.hk_ocr);
        ReadHotKey(hks, "scroll", cfg.hk_scroll);
        ReadHotKey(hks, "record", cfg.hk_record);
        ReadHotKey(hks, "toggle_pins", cfg.hk_toggle_pins);
        ReadHotKey(hks, "quick_save", cfg.hk_quick_save);
    }

    ReadWString(obj, "save_dir", cfg.save_dir);
    ReadWString(obj, "image_format", cfg.image_format);
    ReadInt(obj, "jpg_quality", cfg.jpg_quality);
    cfg.jpg_quality = std::clamp(cfg.jpg_quality, 1, 100);
    ReadBool(obj, "auto_copy_on_save", cfg.auto_copy_on_save);
    ReadBool(obj, "show_notifications", cfg.show_notifications);

    ReadBool(obj, "capture_cursor", cfg.capture_cursor);
    ReadBool(obj, "capture_window_elements", cfg.capture_window_elements);
    ReadBool(obj, "copy_transparent_png_format", cfg.copy_transparent_png_format);
    ReadInt(obj, "default_delay_sec", cfg.default_delay_sec);
    ReadFloat(obj, "default_corner_radius", cfg.default_corner_radius);

    ReadInt(obj, "record_fps", cfg.record_fps);
    cfg.record_fps = std::clamp(cfg.record_fps, 1, 60);
    ReadWString(obj, "record_format", cfg.record_format);
    ReadBool(obj, "record_cursor", cfg.record_cursor);
    ReadBool(obj, "record_show_clicks", cfg.record_show_clicks);

    ReadBool(obj, "autostart", cfg.autostart);
    ReadBool(obj, "close_to_tray", cfg.close_to_tray);
    ReadWString(obj, "language", cfg.language);

    if (auto it = obj.find("beautify"); it != obj.end() && it->second.is_object()) {
        const auto& bobj = *it->second.as_object();
        auto& b = cfg.beautify;
        ReadBool(bobj, "enabled", b.enabled);
        ReadBool(bobj, "rounded_corners", b.rounded_corners);
        ReadFloat(bobj, "corner_radius", b.corner_radius);
        ReadInt(bobj, "padding", b.padding);
        ReadBool(bobj, "transparent_background", b.transparent_background);
        ReadBool(bobj, "use_gradient", b.use_gradient);
        ReadColor(bobj, "bg_color_start", b.bg_color_start);
        ReadColor(bobj, "bg_color_end", b.bg_color_end);
        ReadFloat(bobj, "gradient_angle_deg", b.gradient_angle_deg);
        ReadBool(bobj, "shadow_enabled", b.shadow_enabled);
        ReadFloat(bobj, "shadow_blur", b.shadow_blur);
        ReadFloat(bobj, "shadow_offset_x", b.shadow_offset_x);
        ReadFloat(bobj, "shadow_offset_y", b.shadow_offset_y);
        ReadColor(bobj, "shadow_color", b.shadow_color);
    }

    if (cfg.save_dir.empty()) {
        cfg.save_dir = GetDefaultSaveDir();
    }

    out_config = std::move(cfg);
    return true;
}

bool ConfigStore::Load(AppConfig& out_config, const std::wstring& path, std::wstring* err) {
    out_config = AppConfig::MakeDefault();
    out_config.save_dir = GetDefaultSaveDir();

    const std::wstring target = path.empty() ? ResolveConfigPath() : path;
    std::error_code ec;
    if (!std::filesystem::exists(target, ec)) {
        return true; // defaults are valid when config file does not yet exist
    }

    std::ifstream ifs(std::filesystem::path(target), std::ios::binary);
    if (!ifs) {
        if (err) *err = L"无法打开配置文件进行读取。";
        return false;
    }
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    // Strip UTF-8 BOM if present.
    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }
    return DeserializeFromJson(content, out_config, err);
}

bool ConfigStore::Save(const AppConfig& config, const std::wstring& path, std::wstring* err) {
    const std::wstring target = path.empty() ? ResolveConfigPath() : path;
    const std::filesystem::path p(target);
    if (p.has_parent_path() && !PathUtil::EnsureDirectoryExists(p.parent_path().wstring())) {
        if (err) *err = L"无法创建配置目录。";
        return false;
    }

    const std::string json = SerializeToJson(config);
    const std::wstring tmp_path = target + L".tmp";
    {
        std::ofstream ofs(std::filesystem::path(tmp_path), std::ios::binary | std::ios::trunc);
        if (!ofs) {
            if (err) *err = L"无法创建临时配置文件。";
            return false;
        }
        ofs.write(json.data(), static_cast<std::streamsize>(json.size()));
        ofs.flush();
        if (!ofs) {
            if (err) *err = L"写入配置数据失败。";
            return false;
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), target.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmp_path.c_str());
        if (err) *err = L"保存并替换配置文件失败。";
        return false;
    }
    return true;
}

} // namespace snappin
