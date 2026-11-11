#pragma once
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <filesystem>

class Config
{
public:
    bool Load(const char* filename);
    const char* GetString(const char* key, const char* defaultValue = "");
    int         GetInt(const char* key, int defaultValue = 0);
    bool        GetBool(const char* key, bool defaultValue = true);
    void        SetBool(const char* key, bool value);
    // Deletes the key's line(s) from the cfg file if present. Returns true if anything was removed.
    bool        RemoveKey(const char* key);
    // Renames a key in place, keeping its value. If the new key is already there the old one is just dropped.
    bool        RenameKey(const char* from, const char* to);
    // Drops every key that wasn't read through a Get since Load. Call after the last Get.
    void        PruneUnused();

private:
    void AppendDefault(const char* key, const char* value);
    static std::string StripOptNumber(const std::string& key);

    std::unordered_map<std::string, std::string> m_Values;
    std::unordered_set<std::string> m_Used;
    std::filesystem::path m_ConfigFile;
};