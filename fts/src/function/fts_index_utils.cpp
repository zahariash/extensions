#include "function/fts_index_utils.h"

#include "binder/binder.h"
#include "catalog/catalog.h"
#include "catalog/catalog_entry/node_table_catalog_entry.h"
#include "common/exception/binder.h"
#include "common/exception/connection.h"
#include "index/fts_index.h"
#include "main/client_context.h"
#include "storage/storage_manager.h"
#include "storage/table/node_table.h"
#include "transaction/transaction_context.h"
#include <format>

namespace lbug {
namespace fts_extension {

void FTSIndexUtils::validateIndexExistence(const main::ClientContext& context,
    const catalog::TableCatalogEntry* tableEntry, const std::string& indexName,
    IndexOperation indexOperation) {
    auto catalog = catalog::Catalog::Get(context);
    switch (indexOperation) {
    case IndexOperation::CREATE: {
        if (catalog->containsIndex(transaction::Transaction::Get(context), tableEntry->getTableID(),
                indexName)) {
            throw common::BinderException{std::format("Index {} already exists in table {}.",
                indexName, tableEntry->getName())};
        }
    } break;
    case IndexOperation::DROP:
    case IndexOperation::QUERY: {
        if (!catalog->containsIndex(transaction::Transaction::Get(context),
                tableEntry->getTableID(), indexName)) {
            throw common::BinderException{std::format(
                "Table {} doesn't have an index with name {}.", tableEntry->getName(), indexName)};
        }
    } break;
    default: {
        UNREACHABLE_CODE;
    }
    }
}

catalog::NodeTableCatalogEntry* FTSIndexUtils::bindNodeTable(const main::ClientContext& context,
    const std::string& tableName, const std::string& indexName, IndexOperation indexOperation) {
    binder::Binder::validateTableExistence(context, tableName);
    const auto tableEntry = catalog::Catalog::Get(context)->getTableCatalogEntry(
        transaction::Transaction::Get(context), tableName);
    binder::Binder::validateNodeTableType(tableEntry);
    validateIndexExistence(context, tableEntry, indexName, indexOperation);
    return tableEntry->ptrCast<catalog::NodeTableCatalogEntry>();
}

FTSIndex& FTSIndexUtils::getIndex(const main::ClientContext& context, common::table_id_t tableID,
    const std::string& indexName) {
    const auto table =
        storage::StorageManager::Get(context)->getTable(tableID)->ptrCast<storage::NodeTable>();
    const auto index = table->getIndex(indexName);
    if (!index) {
        throw common::BinderException{
            std::format("Table {} doesn't have an index with name {}.", tableID, indexName)};
    }
    return index.value()->cast<FTSIndex>();
}

void FTSIndexUtils::validateAutoTransaction(const main::ClientContext& context,
    const std::string& funcName) {
    if (!transaction::TransactionContext::Get(context)->isAutoTransaction()) {
        throw common::BinderException{
            std::format("{} is only supported in auto transaction mode.", funcName)};
    }
}

void FTSIndexUtils::validateWritable(const main::ClientContext& context) {
    // A read-only database accepts BEGIN TRANSACTION and refuses the write that follows without
    // ending that transaction, so a rewrite that starts with BEGIN is refused here.
    if (!context.canExecuteWriteQuery()) {
        throw common::ConnectionException(
            "Cannot execute write operations in a read-only database!");
    }
}

} // namespace fts_extension
} // namespace lbug
