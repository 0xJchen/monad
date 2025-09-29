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

#include <category/core/bytes.hpp>
#include <category/core/fiber/priority_pool.hpp>
#include <category/core/result.hpp>
#include <category/execution/ethereum/core/address.hpp>
#include <category/execution/ethereum/core/block.hpp>
#include <category/execution/ethereum/core/transaction.hpp>
#include <category/execution/ethereum/state2/block_state.hpp>
#include <category/mpt/db.hpp>
#include <category/vm/evm/traits.hpp>
#include <category/vm/vm.hpp>

#include <intx/intx.hpp>

#include <memory>
#include <vector>

MONAD_NAMESPACE_BEGIN

// Bundle transaction with metadata
struct BundleTransaction {
    Transaction tx;
    Address sender;
    std::vector<std::optional<Address>> authorities;
    bool can_revert;
    std::optional<uint64_t> refund_percent;
    std::vector<std::pair<Address, uint64_t>> refund_configs;
};

// Bundle inclusion constraints
struct BundleInclusion {
    uint64_t min_block_number;
    std::optional<uint64_t> max_block_number;
};

// Bundle execution result
struct BundleResult {
    bool success;
    uint64_t gas_used;
    intx::uint256 mev_gas_price;
    intx::uint256 profit;
    intx::uint256 refundable_value;
    std::vector<Receipt> receipts;
    std::string error_message;
    std::vector<std::vector<uint8_t>> logs;  // Serialized logs
};

// Bundle executor for MEV simulation
class BundleExecutor {
public:
    BundleExecutor(
        fiber::PriorityPool &pool,
        mpt::Db &db,
        vm::VM &vm,
        uint64_t node_lru_max_mem);

    ~BundleExecutor();

    // Execute bundle sequentially with state continuity
    template <Traits traits>
    Result<BundleResult> execute_bundle(
        Chain const &chain,
        std::vector<BundleTransaction> const &bundle,
        BlockHeader const &header,
        BundleInclusion const &inclusion,
        BlockHashBuffer const &block_hash_buffer);

    // Submit bundle for async execution
    void submit_bundle(
        std::vector<BundleTransaction> bundle,
        BlockHeader header,
        BundleInclusion inclusion,
        void (*complete)(BundleResult *, void *user),
        void *user);

private:
    // Calculate profit from coinbase balance changes
    intx::uint256 calculate_coinbase_profit(
        BlockState const &state,
        Address const &coinbase,
        intx::uint256 const &initial_balance);

    // Process refunds according to bundle configuration
    Result<void> process_refunds(
        std::vector<BundleTransaction> const &bundle,
        intx::uint256 &total_profit,
        intx::uint256 &refundable_value,
        intx::uint256 const &base_fee,
        uint64_t &total_gas_used);

    // Validate inclusion constraints
    bool validate_inclusion(
        BundleInclusion const &inclusion,
        uint64_t block_number);

    fiber::PriorityPool &priority_pool_;
    mpt::Db &db_;
    vm::VM &vm_;
    uint64_t node_lru_max_mem_;
};

MONAD_NAMESPACE_END