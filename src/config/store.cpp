// SPDX-License-Identifier: MIT
#include "store.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include <picojson/picojson.h>
#include <unistd.h>

#include "util/atomicfile.hpp"
#include "util/json.hpp"
#include "util/logging.hpp"

namespace mxldl::config
{
    namespace
    {
        /// Legacy v1.0 names are env-only (§4.5); the file layer must use the
        /// v1.1 schema exclusively.
        bool isEnvOnlyKey(std::string const& key)
        {
            return key == "MXL_CONFIG_FILE" || key == "CONFIG_DIR" || key == "STATE_DIR";
        }

        /// The second name of a setting that has two.
        std::string otherName(std::string const& key)
        {
            return key == "MXL_HISTORY_DURATION_MS" ? "MXL_HISTORY_DURATION_NS" : key == "MXL_HISTORY_DURATION_NS" ? "MXL_HISTORY_DURATION_MS" : key;
        }

        std::optional<std::string> resolveConfigFile(EnvReader const& env)
        {
            if (auto const p = env("MXL_CONFIG_FILE"); p && !p->empty())
            {
                return *p;
            }
            return configDirectory(env) + "/mxl-decklink.json";
        }

        using Changes = std::map<std::string, std::optional<std::string>>;

        /// The format of a flow never changes during the life of its id: an
        /// input that gets another video mode gets new ids for its video and
        /// ANC flow, unless `request` names new ones. Throws when it names an
        /// id that already had another format. An id of the environment cannot
        /// be replaced here. True when `file` was changed.
        bool newFlowIds(Config const& before, Config const& after, Changes const& request, std::map<std::string, std::string>& file,
            std::vector<std::string>& changedKeys)
        {
            bool changed = false;
            for (auto const& ch : after.channels)
            {
                auto const old = std::ranges::find(before.channels, ch.index, &ChannelConfig::index);
                if (old == before.channels.end() || old->direction != Direction::Input || ch.direction != Direction::Input)
                {
                    continue;
                }
                bool const newMode = old->videoModeName != ch.videoModeName;
                auto const replace = [&](std::string const& name, std::optional<util::Uuid> const& oldId, std::optional<util::Uuid> const& id) {
                    if (!id || !oldId)
                    {
                        return;
                    }
                    auto const key = "CH" + std::to_string(ch.index) + "_" + name;
                    auto const named = request.find(key);
                    // The present id with another mode, or the id that the present mode replaced. With
                    // another mode the replaced id may come back: a backup of before the change.
                    bool const usedBefore = newMode ? id == oldId : util::deriveUuid(*id, ch.videoModeName) == *oldId;
                    if (named != request.end() && named->second && usedBefore)
                    {
                        throw ConfigError(key + ": flow " + id->toString() + " had another video mode; leave the key out to get a new id, or set a new one");
                    }
                    if (!newMode || id != oldId)
                    {
                        return;
                    }
                    auto const it = file.find(key);
                    if (it == file.end())
                    {
                        log::warn("flow_id_kept_for_new_format",
                            {{"channel_index", ch.index}, {"flow_id", id->toString()}, {"details", key + " is set by the environment: set a new id there"}});
                        return;
                    }
                    it->second = util::deriveUuid(*id, ch.videoModeName).toString();
                    if (std::ranges::find(changedKeys, key) == changedKeys.end())
                    {
                        changedKeys.push_back(key);
                    }
                    changed = true;
                };
                replace("MXL_VIDEO_FLOW_ID", old->videoFlowId, ch.videoFlowId);
                replace("MXL_ANC_FLOW_ID", old->ancFlowId, ch.ancFlowId);
            }
            return changed;
        }
    }

    char const* settingSourceName(SettingSource s)
    {
        switch (s)
        {
            case SettingSource::Default: return "default";
            case SettingSource::File: return "file";
            case SettingSource::Env: return "env";
        }
        return "?";
    }

    ConfigStore::ConfigStore(EnvReader env)
        : _env(std::move(env))
    {
        _filePath = resolveConfigFile(_env);
        loadFile();
    }

    void ConfigStore::loadFile()
    {
        _fileLayer.clear();
        if (!_filePath || !std::filesystem::exists(*_filePath))
        {
            // §4.5: a missing file is not an error; it is created on first save.
            return;
        }

        std::ifstream in(*_filePath);
        if (!in)
        {
            throw ConfigError("MXL_CONFIG_FILE: cannot read " + *_filePath);
        }
        picojson::value root;
        std::string const err = json::parse(root, in);
        if (!err.empty())
        {
            throw ConfigError("MXL_CONFIG_FILE: invalid JSON in " + *_filePath + ": " + err);
        }
        if (!root.is<picojson::object>())
        {
            throw ConfigError("MXL_CONFIG_FILE: top level must be a JSON object of KEY: \"value\" pairs");
        }
        for (auto const& [key, value] : root.get<picojson::object>())
        {
            if (!lookupSetting(key))
            {
                throw ConfigError("MXL_CONFIG_FILE: unknown configuration key '" + key + "' (the file uses the v1.1 CHx_/global names)");
            }
            if (isEnvOnlyKey(key))
            {
                throw ConfigError("MXL_CONFIG_FILE: key '" + key + "' cannot be set from the file");
            }
            std::string rendered;
            if (value.is<std::string>())
            {
                rendered = value.get<std::string>();
            }
            else if (value.is<bool>())
            {
                rendered = value.get<bool>() ? "true" : "false";
            }
            else if (value.is<double>())
            {
                double const d = value.get<double>();
                if (d == static_cast<double>(static_cast<long long>(d)))
                {
                    rendered = std::to_string(static_cast<long long>(d));
                }
                else
                {
                    throw ConfigError("MXL_CONFIG_FILE: key '" + key + "' must be a string/integer/bool");
                }
            }
            else
            {
                throw ConfigError("MXL_CONFIG_FILE: key '" + key + "' must be a string/integer/bool");
            }
            _fileLayer[key] = rendered;
        }
    }

    EnvReader ConfigStore::mergedReader(std::map<std::string, std::string> const& fileLayer) const
    {
        // §4.5 precedence: env over file. Empty env values count as unset
        // (mirrors the loader's ConfigMap-friendly behavior).
        auto const env = _env;
        return [env, fileLayer](std::string const& name) -> std::optional<std::string> {
            if (auto const v = env(name); v && !v->empty())
            {
                return v;
            }
            if (auto const v = env(otherName(name)); v && !v->empty())
            {
                return std::nullopt; // the environment wins under either name
            }
            if (auto const it = fileLayer.find(name); it != fileLayer.end())
            {
                return it->second;
            }
            return std::nullopt;
        };
    }

    Config ConfigStore::effectiveConfig() const
    {
        std::lock_guard const lock{_mutex};
        return loadConfig(mergedReader(_fileLayer));
    }

    std::optional<std::string> ConfigStore::effectiveValue(std::string const& key) const
    {
        std::lock_guard const lock{_mutex};
        return mergedReader(_fileLayer)(key);
    }

    SettingSource ConfigStore::sourceOf(std::string const& key) const
    {
        std::lock_guard const lock{_mutex};
        if (auto const v = _env(key); v && !v->empty())
        {
            return SettingSource::Env;
        }
        if (_fileLayer.count(key) != 0)
        {
            return SettingSource::File;
        }
        return SettingSource::Default;
    }

    bool ConfigStore::hasFileLayer() const
    {
        return _filePath.has_value();
    }

    std::optional<std::string> ConfigStore::filePath() const
    {
        return _filePath;
    }

    std::vector<std::string> ConfigStore::presentKeys() const
    {
        std::lock_guard const lock{_mutex};
        std::map<std::string, bool> keys;
        for (auto const& [k, v] : _fileLayer)
        {
            keys[k] = true;
        }
        // Environment keys: probe every schema key (global + all channel
        // indices) — the env cannot be enumerated portably through EnvReader.
        for (auto const& meta : settingsSchema())
        {
            if (meta.kind == SettingKind::Global)
            {
                if (auto const v = _env(meta.key); v && !v->empty())
                {
                    keys[meta.key] = true;
                }
            }
            else if (meta.kind == SettingKind::AudioFlow)
            {
                for (int i = 0; i < 16; ++i)
                {
                    for (int af = 0; af < 16; ++af)
                    {
                        auto const key = "CH" + std::to_string(i) + "_AF" + std::to_string(af) + "_" + meta.key;
                        if (auto const v = _env(key); v && !v->empty())
                        {
                            keys[key] = true;
                        }
                    }
                }
            }
            else
            {
                for (int i = 0; i < 16; ++i)
                {
                    auto const key = "CH" + std::to_string(i) + "_" + meta.key;
                    if (auto const v = _env(key); v && !v->empty())
                    {
                        keys[key] = true;
                    }
                }
            }
        }
        std::vector<std::string> out;
        out.reserve(keys.size());
        for (auto const& [k, v] : keys)
        {
            out.push_back(k);
        }
        return out;
    }

    std::variant<ConfigStore::UpdateResult, std::string> ConfigStore::update(std::map<std::string, std::optional<std::string>> const& changes)
    {
        std::lock_guard const lock{_mutex};
        if (!_filePath)
        {
            return std::string("no configuration file configured (set MXL_CONFIG_FILE and mount a config volume) — settings cannot be persisted");
        }

        // Validate the individual keys first.
        for (auto const& [key, value] : changes)
        {
            if (!lookupSetting(key))
            {
                return "unknown configuration key '" + key + "'";
            }
            if (isEnvOnlyKey(key))
            {
                return "key '" + key + "' cannot be set from the file layer";
            }
            if (auto const v = _env(key); v && !v->empty())
            {
                // §7.5.2: env-supplied settings are immutable through the API.
                return "key '" + key + "' is set via environment variable and cannot be changed here";
            }
            if (auto const v = _env(otherName(key)); value && v && !v->empty())
            {
                return "key '" + key + "' is set via environment variable " + otherName(key) + " and cannot be changed here";
            }
        }

        // Build the candidate file layer and validate the merged result.
        auto candidate = _fileLayer;
        std::vector<std::string> changedKeys;
        for (auto const& [key, value] : changes)
        {
            auto const it = candidate.find(key);
            if (value)
            {
                if (it == candidate.end() || it->second != *value)
                {
                    candidate[key] = *value;
                    changedKeys.push_back(key);
                }
            }
            else if (it != candidate.end())
            {
                candidate.erase(it);
                changedKeys.push_back(key);
            }
        }

        Config newConfig;
        try
        {
            newConfig = loadConfig(mergedReader(candidate));
            auto const oldConfig = loadConfig(mergedReader(_fileLayer));
            if (newFlowIds(oldConfig, newConfig, changes, candidate, changedKeys))
            {
                newConfig = loadConfig(mergedReader(candidate));
            }
            if (_editCheck)
            {
                if (auto const err = _editCheck(oldConfig, newConfig))
                {
                    return *err;
                }
            }
        }
        catch (ConfigError const& e)
        {
            return std::string(e.what());
        }

        // Persist atomically (§4.5): temp file, fsync, rename.
        {
            std::string json = "{\n";
            bool first = true;
            for (auto const& [key, value] : candidate)
            {
                if (!first)
                {
                    json += ",\n";
                }
                first = false;
                json += "  \"" + log::jsonEscape(key) + "\": \"" + log::jsonEscape(value) + "\"";
            }
            json += "\n}\n";

            auto const dir = std::filesystem::path(*_filePath).parent_path();
            if (!dir.empty())
            {
                std::error_code ec;
                std::filesystem::create_directories(dir, ec);
            }
            if (auto const failed = util::writeFileAtomic(*_filePath, json); !failed.empty())
            {
                return failed + " (is the config volume mounted writable?)";
            }
        }

        _fileLayer = std::move(candidate);
        log::info("config_file_updated",
            {
                {"path", *_filePath},
                {"changed_keys", static_cast<std::uint64_t>(changedKeys.size())},
            });
        return UpdateResult{std::move(newConfig), std::move(changedKeys)};
    }

    std::string ConfigStore::renderEnvBlock() const
    {
        auto const keys = presentKeys();
        std::lock_guard const lock{_mutex};
        auto const reader = mergedReader(_fileLayer);
        std::string out;
        for (auto const& key : keys)
        {
            if (auto const v = reader(key))
            {
                out += key + "=" + *v + "\n";
            }
        }
        return out;
    }

    std::string ConfigStore::exportDocument() const
    {
        std::lock_guard const lock{_mutex};
        std::string json = "{\"settings\":{";
        bool first = true;
        for (auto const& [key, value] : _fileLayer)
        {
            if (!first)
            {
                json += ',';
            }
            first = false;
            json += "\"" + log::jsonEscape(key) + "\":\"" + log::jsonEscape(value) + "\"";
        }
        json += "}}";
        return json;
    }

    std::variant<ConfigStore::UpdateResult, std::string> ConfigStore::importDocument(std::string const& document)
    {
        picojson::value root;
        auto const err = json::parse(root, document);
        if (!err.empty() || !root.is<picojson::object>())
        {
            return std::string("body must be a JSON object with a settings object");
        }
        auto const& obj = root.get<picojson::object>();
        auto const it = obj.find("settings");
        if (it == obj.end() || !it->second.is<picojson::object>())
        {
            return std::string("body must contain a settings object");
        }
        std::map<std::string, std::optional<std::string>> changes;
        {
            std::lock_guard const lock{_mutex};
            for (auto const& [key, value] : _fileLayer)
            {
                if (auto const envVal = _env(key); envVal && !envVal->empty())
                {
                    continue;
                }
                changes[key] = std::nullopt;
            }
        }
        for (auto const& [key, value] : it->second.get<picojson::object>())
        {
            if (value.is<std::string>())
            {
                changes[key] = value.get<std::string>();
            }
            else if (value.is<bool>())
            {
                changes[key] = value.get<bool>() ? "true" : "false";
            }
            else if (value.is<double>())
            {
                auto const n = value.get<double>();
                if (n == static_cast<double>(static_cast<long long>(n)))
                {
                    changes[key] = std::to_string(static_cast<long long>(n));
                }
                else
                {
                    return "settings." + key + " must be a string";
                }
            }
            else
            {
                return "settings." + key + " must be a string";
            }
        }
        return update(changes);
    }
}
