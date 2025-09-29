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

#pragma once

#include <category/execution/ethereum/chain/chain_config.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

// Opaque types
struct monad_bundle_executor;

// Bundle transaction structure
typedef struct monad_bundle_transaction {
    uint8_t const *rlp_tx;
    size_t rlp_tx_len;

    uint8_t const *sender;
    size_t sender_len;

    uint8_t can_revert;  // boolean

    // Optional refund percent (0-100, 255 means not set)
    uint8_t refund_percent;

    // Refund configs (array of address + percent pairs)
    uint8_t const *refund_configs;
    size_t refund_configs_len;
} monad_bundle_transaction;

// Bundle inclusion constraints
typedef struct monad_bundle_inclusion {
    uint64_t min_block_number;
    uint64_t max_block_number;  // 0 means not set
} monad_bundle_inclusion;

// Bundle execution result
typedef struct monad_bundle_result {
    uint8_t success;  // boolean
    uint64_t gas_used;

    // 256-bit values as byte arrays
    uint8_t mev_gas_price[32];
    uint8_t profit[32];
    uint8_t refundable_value[32];

    // Receipts (RLP encoded)
    uint8_t *receipts_data;
    size_t receipts_len;

    // Error message (null if success)
    char const *error_message;

    // Logs (RLP encoded)
    uint8_t *logs_data;
    size_t logs_len;
} monad_bundle_result;

// Create a new bundle executor
struct monad_bundle_executor *monad_bundle_executor_create(
    unsigned num_threads,
    unsigned num_fibers,
    uint64_t node_lru_max_mem,
    char const *dbpath);

// Destroy bundle executor
void monad_bundle_executor_destroy(struct monad_bundle_executor *);

// Submit bundle for execution
void monad_bundle_executor_submit(
    struct monad_bundle_executor *executor,
    enum monad_chain_config chain_config,

    // Bundle transactions
    monad_bundle_transaction const *bundle,
    size_t bundle_len,

    // Block header (RLP encoded)
    uint8_t const *rlp_header,
    size_t rlp_header_len,

    // Inclusion constraints
    monad_bundle_inclusion const *inclusion,

    // Block ID
    uint8_t const *block_id,
    size_t block_id_len,

    // Completion callback
    void (*complete)(monad_bundle_result *result, void *user),
    void *user);

// Release bundle result memory
void monad_bundle_result_release(monad_bundle_result *result);

#ifdef __cplusplus
}
#endif