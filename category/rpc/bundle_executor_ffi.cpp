// Copyright (C) 2025 Category Labs, Inc.
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <http://www.gnu.org/licenses/>.

#include "bundle_executor.h"
#include "bundle_executor.hpp"

#include <category/core/assert.h>
#include <category/core/bytes.hpp>
#include <category/core/fiber/priority_pool.hpp>
#include <category/execution/ethereum/block_hash_buffer.hpp>
#include <category/execution/ethereum/chain/chain.hpp>
#include <category/execution/ethereum/core/rlp/address_rlp.hpp>
#include <category/execution/ethereum/core/rlp/block_rlp.hpp>
#include <category/execution/ethereum/core/rlp/receipt_rlp.hpp>
#include <category/execution/ethereum/core/rlp/transaction_rlp.hpp>
#include <category/mpt/db.hpp>
#include <category/mpt/ondisk_db_config.hpp>
#include <category/vm/vm.hpp>

#include <cstring>
#include <memory>
#include <vector>

using namespace monad;

// FFI wrapper for bundle executor
struct monad_bundle_executor {
    std::unique_ptr<fiber::PriorityPool> pool;
    std::unique_ptr<mpt::Db> db;
    std::unique_ptr<vm::VM> vm;
    std::unique_ptr<BundleExecutor> executor;
};

// Helper to convert C bundle to C++ bundle
static std::vector<BundleTransaction> convert_bundle(
    monad_bundle_transaction const *c_bundle,
    size_t bundle_len)
{
    std::vector<BundleTransaction> bundle;
    bundle.reserve(bundle_len);

    for (size_t i = 0; i < bundle_len; ++i) {
        auto const &item = c_bundle[i];

        // Decode transaction
        byte_string_view tx_view{item.rlp_tx, item.rlp_tx_len};
        auto tx_result = rlp::decode_transaction(tx_view);
        MONAD_ASSERT(!tx_result.has_error());

        // Decode sender
        byte_string_view sender_view{item.sender, item.sender_len};
        auto sender_result = rlp::decode_address(sender_view);
        MONAD_ASSERT(!sender_result.has_error());

        BundleTransaction bundle_tx{
            .tx = tx_result.assume_value(),
            .sender = sender_result.assume_value(),
            .authorities = {},  // TODO: Handle authorities if needed
            .can_revert = item.can_revert != 0,
            .refund_percent = item.refund_percent < 101
                ? std::optional<uint64_t>{item.refund_percent}
                : std::nullopt,
            .refund_configs = {}  // TODO: Parse refund configs
        };

        bundle.push_back(std::move(bundle_tx));
    }

    return bundle;
}

// Helper to convert C++ result to C result
static monad_bundle_result *convert_result(BundleResult const &cpp_result)
{
    auto *result = new monad_bundle_result{};

    result->success = cpp_result.success ? 1 : 0;
    result->gas_used = cpp_result.gas_used;

    // Convert 256-bit values to byte arrays
    auto mev_gas_bytes = to_bytes(cpp_result.mev_gas_price);
    std::memcpy(result->mev_gas_price, mev_gas_bytes.data(), 32);

    auto profit_bytes = to_bytes(cpp_result.profit);
    std::memcpy(result->profit, profit_bytes.data(), 32);

    auto refundable_bytes = to_bytes(cpp_result.refundable_value);
    std::memcpy(result->refundable_value, refundable_bytes.data(), 32);

    // Encode receipts
    byte_string receipts_rlp;
    for (auto const &receipt : cpp_result.receipts) {
        auto encoded = rlp::encode_receipt(receipt);
        receipts_rlp.append(encoded.begin(), encoded.end());
    }

    if (!receipts_rlp.empty()) {
        result->receipts_len = receipts_rlp.size();
        result->receipts_data = new uint8_t[receipts_rlp.size()];
        std::memcpy(result->receipts_data, receipts_rlp.data(), receipts_rlp.size());
    }

    // Set error message if failed
    if (!cpp_result.success && !cpp_result.error_message.empty()) {
        auto *error_msg = new char[cpp_result.error_message.size() + 1];
        std::strcpy(error_msg, cpp_result.error_message.c_str());
        result->error_message = error_msg;
    }

    // TODO: Encode logs if needed
    result->logs_data = nullptr;
    result->logs_len = 0;

    return result;
}

extern "C" {

struct monad_bundle_executor *monad_bundle_executor_create(
    unsigned num_threads,
    unsigned num_fibers,
    uint64_t node_lru_max_mem,
    char const *dbpath)
{
    try {
        auto *executor = new monad_bundle_executor{};

        // Create fiber pool
        executor->pool = std::make_unique<fiber::PriorityPool>(
            num_threads, num_fibers, false);

        // Open database
        mpt::OndiskDbConfig db_config{
            .path = std::filesystem::path{dbpath},
            .rocksdb_config = {
                .block_cache_size = node_lru_max_mem / 2,
                .max_open_files = 256,
                .write_buffer_size = node_lru_max_mem / 4,
            }
        };
        executor->db = std::make_unique<mpt::Db>(db_config);

        // Create VM
        executor->vm = std::make_unique<vm::VM>();

        // Create bundle executor
        executor->executor = std::make_unique<BundleExecutor>(
            *executor->pool,
            *executor->db,
            *executor->vm,
            node_lru_max_mem);

        return executor;
    }
    catch (...) {
        return nullptr;
    }
}

void monad_bundle_executor_destroy(struct monad_bundle_executor *executor)
{
    delete executor;
}

void monad_bundle_executor_submit(
    struct monad_bundle_executor *executor,
    enum monad_chain_config chain_config,
    monad_bundle_transaction const *bundle,
    size_t bundle_len,
    uint8_t const *rlp_header,
    size_t rlp_header_len,
    monad_bundle_inclusion const *inclusion,
    uint8_t const *block_id,
    size_t block_id_len,
    void (*complete)(monad_bundle_result *result, void *user),
    void *user)
{
    MONAD_ASSERT(executor);
    MONAD_ASSERT(bundle);
    MONAD_ASSERT(rlp_header);
    MONAD_ASSERT(inclusion);

    // Convert bundle
    auto cpp_bundle = convert_bundle(bundle, bundle_len);

    // Decode block header
    byte_string_view header_view{rlp_header, rlp_header_len};
    auto header_result = rlp::decode_block_header(header_view);
    MONAD_ASSERT(!header_result.has_error());
    auto header = header_result.assume_value();

    // Convert inclusion
    BundleInclusion cpp_inclusion{
        .min_block_number = inclusion->min_block_number,
        .max_block_number = inclusion->max_block_number > 0
            ? std::optional<uint64_t>{inclusion->max_block_number}
            : std::nullopt
    };

    // Submit for async execution
    executor->executor->submit_bundle(
        std::move(cpp_bundle),
        std::move(header),
        std::move(cpp_inclusion),
        [complete, user](BundleResult *result, void *) {
            // Convert result and call callback
            auto *c_result = convert_result(*result);
            complete(c_result, user);
            delete result;
        },
        nullptr
    );
}

void monad_bundle_result_release(monad_bundle_result *result)
{
    if (result) {
        delete[] result->receipts_data;
        delete[] result->logs_data;
        delete[] result->error_message;
        delete result;
    }
}

}  // extern "C"