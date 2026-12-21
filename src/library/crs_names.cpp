/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
#include "crs_names.h"

#include <proj.h>
#include <sqlite3.h>

#include <cctype>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "crs_support.h"
#include "gdal_raii.h"

namespace ddb::crsutil
{
    namespace
    {
        struct Code
        {
            std::string authority;
            std::string code;

            std::string definition() const { return authority + ":" + code; }
        };

        using Names = std::unordered_map<std::string, std::vector<Code>>;

        // The database of PROJ as the PROJ contexts GDAL makes find it: the search paths GDAL was given, else
        // PROJ's own (PROJ_DATA, PROJ_LIB)
        std::optional<std::string> databasePath()
        {
            PJ_CONTEXT *context = proj_context_create();
            if (context == nullptr)
                return std::nullopt;
            const CPLStringList searchPaths(OSRGetPROJSearchPaths());
            if (searchPaths.Count() > 0)
                proj_context_set_search_paths(context, searchPaths.Count(), searchPaths.List());
            const char *path = proj_context_get_database_path(context);
            std::optional<std::string> found;
            if (path != nullptr && path[0] != '\0')
                found = path;
            proj_context_destroy(context);
            return found;
        }

        // The names of the projected CRS of the database that are not deprecated. The list of GDAL
        // (OSRGetCRSInfoListFromDatabase) sorts a large union, which SQLite does in a temporary file: the raster
        // helper may write none, and the sandbox it runs in refuses it. A plain query of the table needs none.
        std::shared_ptr<const Names> readNames()
        {
            auto names = std::make_shared<Names>();
            const auto path = databasePath();
            if (!path)
                return names;
            sqlite3 *db = nullptr;
            if (sqlite3_open_v2(path->c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK)
            {
                sqlite3_stmt *statement = nullptr;
                if (sqlite3_prepare_v2(db, "SELECT auth_name, code, name FROM projected_crs WHERE deprecated = 0", -1,
                                       &statement, nullptr) == SQLITE_OK)
                {
                    const auto text = [&](int column) {
                        const auto *value = sqlite3_column_text(statement, column);
                        return value != nullptr ? std::string(reinterpret_cast<const char *>(value)) : std::string();
                    };
                    while (sqlite3_step(statement) == SQLITE_ROW)
                        if (auto name = text(2); !name.empty())
                            (*names)[std::move(name)].push_back({text(0), text(1)});
                }
                sqlite3_finalize(statement);
            }
            sqlite3_close(db);
            return names;
        }

        // The names of the database, read by the first call. A database that cannot be read gives no
        // name and is read again by the next call.
        std::shared_ptr<const Names> names()
        {
            static std::mutex lock;
            static std::shared_ptr<const Names> cached;
            const std::lock_guard<std::mutex> guard(lock);
            if (!cached)
            {
                auto read = readNames();
                if (read->empty())
                    return read;
                cached = std::move(read);
            }
            return cached;
        }


        // The CRS of the entries of one name
        std::optional<NamedCrs> unique(const std::string &name, const std::vector<Code> &codes)
        {
            std::vector<std::string> definitions;
            for (const Code &code : codes)
                definitions.push_back(code.definition());
            const auto common = commonCrs(definitions);
            return common ? std::optional<NamedCrs>(NamedCrs{name, *common}) : std::nullopt;
        }
    } // namespace

    std::optional<std::string> commonCrs(const std::vector<std::string> &definitions)
    {
        if (definitions.empty())
            return std::nullopt;
        OGRSpatialReference first;
        if (setSrsFromUserInput(first, definitions.front().c_str()) != OGRERR_NONE)
            return std::nullopt;
        const std::string *chosen = &definitions.front();
        for (const std::string &definition : definitions)
        {
            OGRSpatialReference other;
            if (setSrsFromUserInput(other, definition.c_str()) != OGRERR_NONE || !isSame(first, other))
                return std::nullopt;
            if (definition.rfind("EPSG:", 0) == 0)
                chosen = &definition;
        }
        return *chosen;
    }

    std::optional<NamedCrs> projectedCrsNamed(const std::string &name)
    {
        const auto all = names();
        const auto found = all->find(name);
        return found != all->end() ? unique(name, found->second) : std::nullopt;
    }

    std::optional<NamedCrs> projectedCrsIn(const std::string &part)
    {
        const auto all = names();
        // A name of ESRI joins its words with '_' ("Moon_2000_North_Pole_Stereographic"): what follows one is
        // a piece of a name, even when that piece is the name of another CRS
        const auto isWordCharacter = [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_'; };
        for (size_t start = 0; start < part.size(); start++)
        {
            if (start > 0 && isWordCharacter(part[start - 1]))
                continue;
            const std::string name = part.substr(start);
            // The longest name is the one: when it is ambiguous a shorter end is no better
            if (const auto found = all->find(name); found != all->end())
                return unique(name, found->second);
        }
        return std::nullopt;
    }
} // namespace ddb::crsutil
