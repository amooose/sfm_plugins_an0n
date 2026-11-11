#include "config.h"
#include <fstream>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <sstream>

bool Config::Load(const char* filename)
{
    m_Values.clear();
    namespace fs = std::filesystem;

    fs::path configDir = fs::current_path() / "workshop" / "addons" / "config";
    if (!fs::exists(configDir))
        fs::create_directories(configDir);

    m_ConfigFile = configDir / filename;

    if (!fs::exists(m_ConfigFile))
    {
        std::ofstream out(m_ConfigFile);
        out <<
            "memclear=1\n"
            "smartKeyDrag=1\n"
            "reduceFKLag=1\n"
            "timelineFPSBoost=1\n"
            "skipResMsg=1\n";
    }

    std::ifstream file(m_ConfigFile);
    if (!file.is_open())
        return false;

    std::string line, rewritten;
    bool migrated = false;
    while (std::getline(file, line))
    {
        size_t pos = line.find('=');
        if (line.empty() || line[0] == '#' || pos == std::string::npos)
        {
            rewritten += line + '\n';
            continue;
        }
        std::string key = line.substr(0, pos);
        std::string name = StripOptNumber(key);
        if (name != key)
        {
            migrated = true;
            if (m_Values.count(name))
                continue;
            line = name + line.substr(pos);
        }
        m_Values[name] = line.substr(name.size() + 1);
        rewritten += line + '\n';
    }
    file.close();

    if (migrated)
    {
        std::ofstream out(m_ConfigFile, std::ios::trunc);
        out << rewritten;
    }
    return true;
}

std::string Config::StripOptNumber(const std::string& key)
{
    if (key.size() < 5 || key.compare(0, 3, "opt") != 0)
        return key;
    size_t i = 3;
    while (i < key.size() && isdigit((unsigned char)key[i]))
        i++;
    if (i == 3 || i + 1 >= key.size() || key[i] != '_')
        return key;
    return key.substr(i + 1);
}

void Config::AppendDefault(const char* key, const char* value)
{
    m_Values[key] = value;

    std::string contents;
    {
        std::ifstream in(m_ConfigFile, std::ios::binary);
        std::ostringstream ss;
        ss << in.rdbuf();
        contents = ss.str();
    }

    std::ofstream out(m_ConfigFile, std::ios::app);
    if (!contents.empty() && contents.back() != '\n')
        out << '\n';
    out << key << "=" << value << "\n";
}

const char* Config::GetString(const char* key, const char* defaultValue)
{
    m_Used.insert(key);
    auto it = m_Values.find(key);
    if (it != m_Values.end())
        return it->second.c_str();

    AppendDefault(key, defaultValue);
    return m_Values[key].c_str();
}

int Config::GetInt(const char* key, int defaultValue)
{
    m_Used.insert(key);
    auto it = m_Values.find(key);
    if (it != m_Values.end())
        return atoi(it->second.c_str());

    AppendDefault(key, std::to_string(defaultValue).c_str());
    return defaultValue;
}

bool Config::GetBool(const char* key, bool defaultValue)
{
    m_Used.insert(key);
    auto it = m_Values.find(key);
    if (it != m_Values.end())
        return atoi(it->second.c_str()) != 0;

    AppendDefault(key, defaultValue ? "1" : "0");
    return defaultValue;
}

bool Config::RemoveKey(const char* key)
{
    m_Values.erase(key);

    std::ifstream in(m_ConfigFile);
    if (!in.is_open())
        return false;

    std::string kept, line;
    bool removed = false;
    while (std::getline(in, line))
    {
        size_t pos = line.find('=');
        if (!line.empty() && line[0] != '#' && pos == strlen(key) && line.compare(0, pos, key) == 0)
        {
            removed = true;
            continue;
        }
        kept += line;
        kept += '\n';
    }
    in.close();

    if (removed)
    {
        std::ofstream out(m_ConfigFile, std::ios::trunc);
        out << kept;
    }
    return removed;
}

void Config::PruneUnused()
{
    std::ifstream in(m_ConfigFile);
    if (!in.is_open())
        return;

    std::string kept, line;
    bool pruned = false;
    while (std::getline(in, line))
    {
        size_t pos = line.find('=');
        if (!line.empty() && line[0] != '#' && pos != std::string::npos && !m_Used.count(line.substr(0, pos)))
        {
            m_Values.erase(line.substr(0, pos));
            pruned = true;
            continue;
        }
        kept += line;
        kept += '\n';
    }
    in.close();

    if (pruned)
    {
        std::ofstream out(m_ConfigFile, std::ios::trunc);
        out << kept;
    }
}

bool Config::RenameKey(const char* from, const char* to)
{
    auto it = m_Values.find(from);
    if (it == m_Values.end())
        return false;
    if (m_Values.count(to))
        return RemoveKey(from);
    m_Values[to] = it->second;
    m_Values.erase(from);

    std::ifstream in(m_ConfigFile);
    if (!in.is_open())
        return false;

    std::string kept, line;
    while (std::getline(in, line))
    {
        size_t pos = line.find('=');
        if (!line.empty() && line[0] != '#' && pos == strlen(from) && line.compare(0, pos, from) == 0)
            line = std::string(to) + line.substr(pos);
        kept += line;
        kept += '\n';
    }
    in.close();

    std::ofstream out(m_ConfigFile, std::ios::trunc);
    out << kept;
    return true;
}

void Config::SetBool(const char* key, bool value)
{
    m_Values[key] = value ? "1" : "0";

    std::ofstream out(m_ConfigFile);
    for (auto& pair : m_Values)
        out << pair.first << "=" << pair.second << "\n";
}