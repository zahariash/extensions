#pragma once

#include <string>

#include "common/types/types.h"

namespace lbug {
namespace catalog {
class TableCatalogEntry;
class NodeTableCatalogEntry;
} // namespace catalog

namespace main {
class ClientContext;
}

namespace fts_extension {

class FTSIndex;

struct FTSIndexUtils {
    enum class IndexOperation { CREATE, QUERY, DROP };

    static void validateIndexExistence(const main::ClientContext& context,
        const catalog::TableCatalogEntry* tableEntry, const std::string& indexName,
        IndexOperation indexOperation);

    static catalog::NodeTableCatalogEntry* bindNodeTable(const main::ClientContext& context,
        const std::string& tableName, const std::string& indexName, IndexOperation indexOperation);

    static FTSIndex& getIndex(const main::ClientContext& context, common::table_id_t tableID,
        const std::string& indexName);

    static void validateAutoTransaction(const main::ClientContext& context,
        const std::string& funcName);

    static void validateWritable(const main::ClientContext& context);
};

} // namespace fts_extension
} // namespace lbug
