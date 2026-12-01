/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/. */
// Reading the index: path predicates, entry listings and searches, and their writers.
#include "dbops.h"
#include "index_internal.h"

#include "entry_filters.h"
#include "entry_path.h"
#include "constants.h"
#include "userprofile.h"
#include "exceptions.h"
#include "index_sql.h"
#include "logger.h"
#include "mio.h"
#include "stringutil.h"
#include "utf8.h"

#include <algorithm>
#include <map>
#include <memory>
#include <optional>

namespace ddb
{

    namespace
    {
        // The paths a listing is about: those given, else the working directory when it is inside the
        // dataset, else the dataset root
        std::vector<fs::path> listedPaths(Database *db, const std::vector<std::string> &paths)
        {
            if (!paths.empty())
                return io::fromUtf8(paths);

            const fs::path directory = db->rootDirectory();
            const auto currentPath = fs::current_path();
            auto root = io::Path(directory);

            // If we are inside ddb folder we can use our current path
            // otherwise we should reset to root folder
            // I.E: \home\tmp\ddb ls -w \home\img
            return {root.isParentOf(fs::current_path()) ? io::fromUtf8(io::Path(currentPath).generic()) : directory};
        }

        // The entries of the index that a listed path names: the entry at the path, or those its pattern matches
        std::vector<Entry> namedEntries(Database *db, const fs::path &path)
        {
            const auto pathStr = io::Path(path).relativeTo(db->rootDirectory()).generic();
            const auto depth = static_cast<int>(std::count(pathStr.begin(), pathStr.end(), '/'));
            return getMatchingEntries(db, io::fromUtf8(pathStr), depth + 1);
        }

        // The entries listIndex writes for the paths, sorted by path
        std::vector<Entry> listedEntries(Database *db, const std::vector<fs::path> &pathList, bool recursive, int maxRecursionDepth)
        {
            const fs::path directory = db->rootDirectory();

            std::vector<Entry> baseEntries;
            bool expandFolders = recursive;

            for (const fs::path &path : pathList)
            {
                // Let's expand only if we were asked to list a different folder
                expandFolders = expandFolders || !io::Path(path).relativeTo(directory).generic().empty();

                std::vector<Entry> matches = namedEntries(db, path);
                baseEntries.insert(baseEntries.end(), matches.begin(), matches.end());
            }

            // Remove duplicates
            sort(baseEntries.begin(), baseEntries.end(), [](const Entry &l, const Entry &r)
                 { return l.path < r.path; });
            baseEntries.erase(unique(baseEntries.begin(), baseEntries.end(), [](const Entry &l, const Entry &r)
                                     { return l.path == r.path; }),
                              baseEntries.end());

            // Sort by type
            sort(baseEntries.begin(), baseEntries.end(), [](const Entry &l, const Entry &r)
                 { return l.type < r.type; });

            const bool isSingle = pathList.size() == baseEntries.size();

            std::vector<Entry> outputEntries;

            for (const Entry &entry : baseEntries)
            {
                if (!isFolderType(entry.type))
                    outputEntries.emplace_back(Entry(entry));
                else
                {
                    if (!isSingle || !expandFolders)
                        outputEntries.emplace_back(Entry(entry));

                    if (expandFolders)
                    {
                        const auto depth = recursive ? maxRecursionDepth : entry.depth + 2;
                        std::vector<Entry> entries = getMatchingEntries(db, io::fromUtf8(entry.path), depth, true);
                        for (const Entry &e : entries)
                            outputEntries.emplace_back(Entry(e));
                    }
                }
            }

            // Sort by path
            std::sort(outputEntries.begin(), outputEntries.end(), [](const Entry &l, const Entry &r)
                      { return l.path < r.path; });

            return outputEntries;
        }

        // The root of the nearest nested dataset that holds `path`: the folder from `root` (not included) down
        // to the path (included) that has an index of its own. Nothing for a path outside the root, or
        // with none.
        std::optional<fs::path> nestedDatasetRoot(const fs::path &root, const fs::path &path)
        {
            const fs::path relative = io::Path(path).relativeTo(root).get();
            if (relative.empty() || relative.is_absolute() || *relative.begin() == "..")
                return std::nullopt;

            std::vector<fs::path> folders;
            fs::path folder = root;
            for (const auto &part : relative)
                folders.push_back(folder /= part);

            for (auto it = folders.rbegin(); it != folders.rend(); ++it)
            {
                std::error_code ec;
                if (fs::is_regular_file(*it / DDB_FOLDER / DDB_DATABASE_FILE, ec) && !ec)
                    return *it;
            }
            return std::nullopt;
        }

        // The entries of the paths listed from their own dataset: a path that this index has no
        // row for and that lies in a nested dataset is listed from that dataset (and from a dataset nested in
        // it, the same way), with its paths. The rows of this index win, also when they list nothing (an
        // entry of a nested dataset with no files below it here).
        std::vector<Entry> listedEntriesWithNested(Database *db, const std::vector<fs::path> &pathList, bool recursive, int maxRecursionDepth)
        {
            const fs::path root = db->rootDirectory();
            std::vector<fs::path> own;
            std::map<fs::path, std::vector<fs::path>> nested;

            for (const fs::path &path : pathList)
            {
                const auto nestedRoot = nestedDatasetRoot(root, path);
                if (nestedRoot && namedEntries(db, path).empty())
                    nested[*nestedRoot].push_back(path);
                else
                    own.push_back(path);
            }

            std::vector<Entry> entries;
            if (!own.empty())
                entries = listedEntries(db, own, recursive, maxRecursionDepth);

            for (const auto &[nestedRoot, nestedPaths] : nested)
            {
                std::unique_ptr<Database> nestedDb;
                try
                {
                    nestedDb = ddb::open(io::toUtf8(nestedRoot), false);
                }
                catch (const AppException &e)
                {
                    // A folder whose index cannot be opened is a plain folder (as when it is added)
                    LOGD << "Not listing " << io::toUtf8(nestedRoot) << " as a dataset: " << e.what();
                    continue;
                }
                auto more = listedEntriesWithNested(nestedDb.get(), nestedPaths, recursive, maxRecursionDepth);
                entries.insert(entries.end(), std::make_move_iterator(more.begin()), std::make_move_iterator(more.end()));
            }

            if (!nested.empty())
                std::sort(entries.begin(), entries.end(), [](const Entry &l, const Entry &r)
                          { return l.path < r.path; });
            return entries;
        }
    } // namespace

    void listIndex(Database *db, const std::vector<std::string> &paths, std::ostream &output, OutputFormat format, bool recursive, int maxRecursionDepth)
    {
        requireOutputFormat(format, {OutputFormat::Text, OutputFormat::Json});

        writeEntries(output, listedEntries(db, listedPaths(db, paths), recursive, maxRecursionDepth), format);
    }

    void listIndexWithNested(Database *db, const std::vector<std::string> &paths, std::ostream &output, OutputFormat format, bool recursive, int maxRecursionDepth)
    {
        requireOutputFormat(format, {OutputFormat::Text, OutputFormat::Json});

        writeEntries(output, listedEntriesWithNested(db, listedPaths(db, paths), recursive, maxRecursionDepth), format);
    }

    void searchIndex(Database *db, const std::string &query, std::ostream &out, OutputFormat format)
    {
        auto entries = getMatchingEntries(db, io::fromUtf8(query), 0, false);
        std::sort(entries.begin(), entries.end(), [](const Entry &l, const Entry &r)
                  { return l.path < r.path; });

        writeEntries(out, entries, format);
    }

    void writeEntries(std::ostream &out, const std::vector<Entry> &entries, OutputFormat format,
                      const EntryJsonDecorator &decorate)
    {
        requireOutputFormat(format, {OutputFormat::Text, OutputFormat::Json});

        if (format == OutputFormat::Text)
        {
            for (const auto &e : entries)
                out << e.path << std::endl;
            return;
        }

        JsonArrayWriter writer(out);
        for (const auto &e : entries)
        {
            json j = e;
            if (decorate)
                decorate(e, j);
            writer.write(j);
        }
        writer.finish();
    }

    static std::string sanitize_query_param(const std::string &str)
    {
        std::string res(str);

        // TAKES INTO ACCOUNT PATHS THAT CONTAINS EVERY SORT OF STUFF
        str::replaceAll(res, "/", "//");
        str::replaceAll(res, "%", "/%");
        // str::replaceAll(res, "_", "/_");
        str::replaceAll(res, "*", "%");

        return res;
    }

    // The entries below `folder` (an index range: '0' is the character after '/', so sibling
    // folders such as "folder2" are excluded)
    PathPredicate descendantsPredicate(const std::string &folder, const std::string &column)
    {
        return {column + " >= ? AND " + column + " < ?", {folder + "/", folder + "0"}};
    }

    PathPredicate selfAndDescendantsPredicate(const std::string &folder, const std::string &column)
    {
        auto descendants = descendantsPredicate(folder, column);
        descendants.sql = "(" + column + " = ? OR (" + descendants.sql + "))";
        descendants.bindings.insert(descendants.bindings.begin(), folder);
        return descendants;
    }

    PathPredicate buildPathPredicate(const std::string &query, bool isFolder, const std::string &column)
    {
        if (query.empty())
            return {};

        if (query.find('*') != std::string::npos)
        {
            // Wildcards need LIKE, which cannot use the (case-sensitive) primary key index
            auto pattern = sanitize_query_param(query);
            if (isFolder)
                pattern += "//%";
            return {column + " LIKE ? ESCAPE '/'", {pattern}};
        }

        if (isFolder)
            return descendantsPredicate(query, column);

        return {column + " = ?", {query}};
    }

    void bindPathPredicate(Statement &statement, const PathPredicate &predicate, int firstParam)
    {
        for (size_t i = 0; i < predicate.bindings.size(); i++)
            statement.bind(firstParam + static_cast<int>(i), predicate.bindings[i]);
    }

    std::vector<Entry> getMatchingEntries(Database *db, const fs::path &path,
                                          int maxRecursionDepth, bool isFolder)
    {
        // 0 is ALL_DEPTHS
        if (maxRecursionDepth < 0)
            throw FSException("Max recursion depth cannot be negative");

        const auto query = io::toUtf8(path);

        LOGD << "Query: " << query;

        const auto predicate = buildPathPredicate(query, isFolder, "e.path");

        LOGD << "Predicate: " << (predicate.sql.empty() ? "<all>" : predicate.sql);

        SqlConditions conditions;
        conditions.add(predicate);
        if (maxRecursionDepth > 0)
            conditions.addAtMost("e.depth", maxRecursionDepth - 1);

        auto q = db->query(selectEntries(EntryColumns::Meta) + conditions.whereClause());
        conditions.bind(*q);

        std::vector<Entry> entries;

        while (q->fetch())
        {
            Entry e;
            readEntry(*q, EntryColumns::Meta, e);
            entries.push_back(std::move(e));
        }

        q->reset();

        return entries;
    }

    namespace
    {
        // LIKE pattern (escape character '/') matching every path whose file name may match
        // namePattern; matchesNamePattern() decides. '%' can span folders, so it selects more.
        // SQLite's LIKE folds ASCII letters only, so when matchesNamePattern() folds Unicode (a
        // valid UTF-8 pattern) a non-ASCII character, and an ASCII letter that a non-ASCII one
        // folds to as well (K, S), becomes '_' (one character: simple folding keeps the count).
        std::string namePatternToLike(const std::string &namePattern)
        {
            const bool unicodeFolding = utf8::isValid(namePattern);
            std::string like = "%//";
            size_t i = 0;
            while (i < namePattern.size()) {
                const char c = namePattern[i];
                char32_t cp;
                if (unicodeFolding && static_cast<unsigned char>(c) >= 0x80 &&
                    utf8::decode(namePattern, i, cp)) {
                    like += '_';
                    continue;
                }
                i++;
                if (c == '*')
                    like += '%';
                else if (c == '?' || (unicodeFolding && utf8::hasNonAsciiFoldVariant(c)))
                    like += '_';
                else
                {
                    if (c == '/' || c == '%' || c == '_')
                        like += '/';
                    like += c;
                }
            }
            return like;
        }

        std::string fileName(const std::string &path)
        {
            const auto slash = path.rfind('/');
            return slash == std::string::npos ? path : path.substr(slash + 1);
        }
    } // namespace

    std::vector<Entry> listEntries(Database *db, const EntryQuery &query)
    {
        const std::string folder = requireEntryFolder(query.folder);

        SqlConditions conditions;

        if (!folder.empty())
        {
            const auto self = getEntry(db, folder);
            if (self && !isFolderType(self->type))
                conditions.add(PathPredicate{"e.path = ?", {folder}});
            else
            {
                conditions.add(descendantsPredicate(folder, "e.path"));
                if (!query.recursive)
                    conditions.addEquals("e.depth", static_cast<int>(std::count(folder.begin(), folder.end(), '/')) + 1);
            }
        }
        else if (!query.recursive)
            conditions.addEquals("e.depth", 0);

        if (!query.types.empty())
            conditions.addEntryTypes("e.type", query.types);

        if (!query.namePattern.empty())
            conditions.add(PathPredicate{"('/' || e.path) LIKE ? ESCAPE '/'", {namePatternToLike(query.namePattern)}});

        const EntryColumns columns = query.withDetails ? EntryColumns::Meta : EntryColumns::Summary;
        auto q = db->query(selectEntries(columns) + conditions.whereClause() + " ORDER BY e.path");
        conditions.bind(*q);

        std::vector<Entry> entries;
        while (q->fetch())
        {
            if (!query.namePattern.empty() && !filters::matchesNamePattern(fileName(q->getText(0)), query.namePattern))
                continue;

            Entry e;
            readEntry(*q, columns, e);
            entries.push_back(std::move(e));
        }

        return entries;
    }

    // The entry stored at `path`, read up to `columns`
    static std::optional<Entry> readEntryAt(Database *db, const std::string &path, EntryColumns columns)
    {
        auto q = db->query(selectEntries(columns) + " WHERE e.path = ?");
        q->bind(1, path);

        if (!q->fetch())
            return std::nullopt;

        Entry entry;
        readEntry(*q, columns, entry);
        return entry;
    }

    std::optional<Entry> getEntry(Database *db, const std::string &path)
    {
        return readEntryAt(db, path, EntryColumns::Geometries);
    }

    std::optional<Entry> getEntryWithMeta(Database *db, const std::string &path)
    {
        return readEntryAt(db, path, EntryColumns::Meta);
    }

} // namespace ddb
