// SettingsFile.h
//
// One settings file of a plugin: read in OnEnable, written by SaveSettings.
//
//     m_file.Load(DirectoryPath() / "config" / "settings.json",
//                 [this](const std::string& text) { return FromText(text); },   // false: no settings text
//                 [this] { return ToText(); });
//     m_file.Save(ToText());
//
// - The host calls SaveSettings every minute, changed or not: Save writes only a text that differs
//   from the one on disk.
// - The text goes to a temporary file, is flushed to the disk and replaces the old file in one step:
//   a crash or a power cut leaves the old settings or the new ones, never half a file.
// - A file that is there but cannot be opened (another program holds it) or understood (damaged) is
//   not a first start. The plugin runs on its defaults, and they do not replace the file: nothing is
//   written until a setting changes, and the old file is kept beside the new one then, as
//   <name>.unreadable or <name>.corrupt.
#pragma once

#include "core/FileIO.h"   // FileIO::AtomicWrite

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <utility>

class SettingsFile {
public:
    enum class State {
        NotLoaded,    // Load was not called: Save writes nothing
        Missing,      // no file yet: the first start
        Loaded,
        Unreadable,   // there, but it could not be opened
        Corrupt,      // read, but not a settings text
    };

    // parse(text) takes the settings from the file's text and returns false when it is not one.
    // toText() is the text of the settings as they are after that.
    template <class Parse, class ToText>
    State Load(std::filesystem::path file, Parse&& parse, ToText&& toText) {
        const State before = m_state;
        m_path = std::move(file);
        m_text.clear();
        std::string text;
        m_state = Read(text);
        if (m_state == State::Loaded && !parse(std::as_const(text))) m_state = State::Corrupt;
        if (m_state == State::Loaded) m_text = std::move(text);
        else if (Held()) m_text = toText();   // the defaults: not written while they stay as they are
        m_report = Held() && m_state != before;
        return m_state;
    }

    // True: `text` needs no write or was written. After a failure the next call tries again.
    bool Save(const std::string& text) {
        std::error_code ec;
        switch (m_state) {
        case State::NotLoaded: return false;
        case State::Loaded:
            if (text == m_text && std::filesystem::exists(m_path, ec)) return true;
            break;
        case State::Unreadable:
        case State::Corrupt:
            if (text == m_text) return true;
            if (!KeepOldFile()) return false;
            break;
        case State::Missing: break;
        }
        std::filesystem::create_directories(m_path.parent_path(), ec);
        if (!FileIO::AtomicWrite(m_path, text)) return false;
        m_text = text;
        m_state = State::Loaded;
        return true;
    }

    // The file could not be opened before and no setting changed since: SaveSettings calls Load again.
    bool ShouldReadAgain(const std::string& text) const {
        return m_state == State::Unreadable && text == m_text;
    }

    // A line for the program log, once, when the last Load could not use the file; else "".
    std::string TakeProblem() {
        if (!m_report) return {};
        m_report = false;
        const std::string name = m_path.filename().string();
        return m_state == State::Corrupt
            ? name + " is damaged: the default settings are used, and the damaged file is kept as " + name +
                  ".corrupt when you change a setting"
            : name + " could not be opened: the default settings are used until it can be read, or until you "
                     "change a setting";
    }

private:
    bool Held() const { return m_state == State::Unreadable || m_state == State::Corrupt; }

    State Read(std::string& text) const {
        std::error_code ec;
        if (std::filesystem::status(m_path, ec).type() == std::filesystem::file_type::not_found) return State::Missing;
        std::ifstream in(m_path);
        if (!in.is_open()) return State::Unreadable;
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        return State::Loaded;
    }

    // Before the first write over a file that was not read. A file no program lets us copy is moved.
    bool KeepOldFile() const {
        std::error_code ec;
        if (std::filesystem::status(m_path, ec).type() == std::filesystem::file_type::not_found) return true;
        std::filesystem::path kept = m_path;
        kept += m_state == State::Corrupt ? L".corrupt" : L".unreadable";
        if (std::filesystem::copy_file(m_path, kept, std::filesystem::copy_options::overwrite_existing, ec)) return true;
        std::filesystem::rename(m_path, kept, ec);
        return !ec;
    }

    std::filesystem::path m_path;
    std::string m_text;   // Loaded: the text on disk; Unreadable, Corrupt: the defaults' text
    State m_state = State::NotLoaded;
    bool m_report = false;
};
