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

#include "bundle_executor.hpp"

#include <category/core/assert.h>
#include <category/execution/ethereum/chain/chain.hpp>
#include <category/execution/ethereum/execute_transaction.hpp>
#include <category/execution/ethereum/state3/state.hpp>
#include <category/execution/ethereum/types/incarnation.hpp>
#include <category/execution/ethereum/validate_transaction.hpp>
#include <category/vm/evm/switch_traits.hpp>

#include <boost/outcome/try.hpp>
#include <quill/Quill.h>

#include <chrono>

MONAD_NAMESPACE_BEGIN

// Maximum payout cost for refunds (gas units)
static constexpr uint64_t SBUNDLE_PAYOUT_MAX_COST = 30'000;

BundleExecutor::BundleExecutor(
    fiber::PriorityPool &pool,
    mpt::Db &db,
    vm::VM &vm,
    uint64_t node_lru_max_mem)
    : priority_pool_{pool}, db_{db}, vm_{vm}, node_lru_max_mem_{node_lru_max_mem}
{
}

BundleExecutor::~BundleExecutor() = default;

template <Traits traits>
Result<BundleResult> BundleExecutor::execute_bundle(
    Chain const &chain,
    std::vector<BundleTransaction> const &bundle,
    BlockHeader const &header,
    BundleInclusion const &inclusion,
    BlockHashBuffer const &block_hash_buffer)
{
    BundleResult result{};
    result.success = false;

    // Validate inclusion constraints
    if (!validate_inclusion(inclusion, header.number)) {
        result.error_message = "Invalid inclusion constraints";
        return result;
    }

    // Create bundle-specific block state
    BlockState bundle_state{db_, vm_};

    Address const coinbase = header.beneficiary;
    intx::uint256 const base_fee = header.base_fee_per_gas.value_or(0);

    // Get initial coinbase balance for profit tracking
    State initial_state{bundle_state, Incarnation{header.number, 0}};
    auto const initial_coinbase_balance = initial_state.get_balance(coinbase);

    uint64_t total_gas_used = 0;
    intx::uint256 total_profit = 0;
    intx::uint256 refundable_value = 0;
    intx::uint256 coinbase_balance_before = initial_coinbase_balance;

    // CRITICAL: Execute transactions SEQUENTIALLY for state continuity
    for (size_t i = 0; i < bundle.size(); ++i) {
        auto const &item = bundle[i];

        // Validate transaction statically
        auto validation_result = static_validate_transaction<traits>(
            item.tx,
            header.base_fee_per_gas,
            header.excess_blob_gas,
            chain.get_chain_id(),
            chain.get_max_code_size(header.number)
        );

        if (validation_result.has_error()) {
            if (!item.can_revert) {
                result.error_message = "Transaction validation failed: " +
                    std::string(validation_result.assume_error().message());
                return result;
            }
            continue;  // Skip this transaction if it can revert
        }

        // Create transaction-specific state
        // IMPORTANT: Use bundle_state (not db_) to see previous tx changes
        State tx_state{bundle_state, Incarnation{header.number, static_cast<uint32_t>(i + 1)}};

        // Execute transaction using ExecuteTransaction functor
        ExecuteTransaction<traits> executor{
            chain,
            static_cast<uint64_t>(i),
            item.tx,
            item.sender,
            item.authorities,
            header,
            block_hash_buffer,
            bundle_state,  // Pass bundle_state for continuity
            BlockMetrics{},  // Dummy metrics for bundle
            boost::fibers::promise<void>{},  // No promise needed for sequential
            NoopCallTracer{},  // No tracing for now
            [](Address const &, Transaction const &, uint64_t, State &) { return false; }
        };

        // Execute the transaction
        auto exec_result = executor();

        if (exec_result.has_error()) {
            if (!item.can_revert) {
                result.error_message = "Transaction execution failed: " +
                    std::string(exec_result.assume_error().message());
                return result;
            }
            continue;  // Skip if can revert
        }

        Receipt receipt = exec_result.assume_value();

        // Check if transaction reverted
        if (receipt.success == 0 && !item.can_revert) {
            result.error_message = "Transaction reverted but can_revert=false";
            return result;
        }

        // CRITICAL: Merge state immediately for continuity
        // This ensures next transaction sees this one's changes
        if (!bundle_state.can_merge(tx_state)) {
            result.error_message = "State merge conflict in bundle";
            return result;
        }
        bundle_state.merge(tx_state);

        // Track gas usage
        total_gas_used += receipt.gas_used;
        result.receipts.push_back(receipt);

        // Calculate profit from coinbase balance change
        State current_state{bundle_state, Incarnation{header.number, static_cast<uint32_t>(i + 2)}};
        auto const coinbase_balance_after = current_state.get_balance(coinbase);
        auto const tx_profit = coinbase_balance_after - coinbase_balance_before;

        total_profit += tx_profit;

        // Add to refundable value if no refund percent specified
        if (!item.refund_percent.has_value()) {
            refundable_value += tx_profit;
        }

        coinbase_balance_before = coinbase_balance_after;

        LOG_TRACE("Bundle tx {} executed: gas_used={}, profit={}",
                  i, receipt.gas_used, tx_profit);
    }

    // Process refunds
    auto refund_result = process_refunds(
        bundle, total_profit, refundable_value, base_fee, total_gas_used
    );

    if (refund_result.has_error()) {
        result.error_message = "Refund processing failed";
        return result;
    }

    // Calculate MEV gas price
    result.mev_gas_price = total_gas_used > 0
        ? total_profit / total_gas_used
        : 0;

    // Fill result
    result.success = true;
    result.gas_used = total_gas_used;
    result.profit = total_profit;
    result.refundable_value = refundable_value;

    LOG_INFO("Bundle executed successfully: {} txs, gas_used={}, profit={}",
             bundle.size(), total_gas_used, total_profit);

    return result;
}

intx::uint256 BundleExecutor::calculate_coinbase_profit(
    BlockState const &state,
    Address const &coinbase,
    intx::uint256 const &initial_balance)
{
    State current{const_cast<BlockState &>(state), Incarnation{0, 0}};
    return current.get_balance(coinbase) - initial_balance;
}

Result<void> BundleExecutor::process_refunds(
    std::vector<BundleTransaction> const &bundle,
    intx::uint256 &total_profit,
    intx::uint256 &refundable_value,
    intx::uint256 const &base_fee,
    uint64_t &total_gas_used)
{
    for (auto const &item : bundle) {
        if (item.refund_percent.has_value()) {
            uint64_t const refund_percent = item.refund_percent.value();

            // Use default refund config if not specified
            auto refund_configs = item.refund_configs;
            if (refund_configs.empty()) {
                refund_configs.push_back({item.sender, 100});
            }

            // Calculate payout transaction fee
            intx::uint256 const payout_tx_fee =
                base_fee * SBUNDLE_PAYOUT_MAX_COST * refund_configs.size();

            // Add gas for payout transactions
            total_gas_used += SBUNDLE_PAYOUT_MAX_COST * refund_configs.size();

            // Calculate payout value
            intx::uint256 const payout_value =
                refundable_value * refund_percent / 100;

            if (payout_tx_fee > payout_value) {
                return TransactionError::InsufficientFunds;
            }

            // Adjust totals
            if (payout_value > total_profit) {
                return TransactionError::InsufficientFunds;
            }
            total_profit -= payout_value;

            if (payout_value > refundable_value) {
                return TransactionError::InsufficientFunds;
            }
            refundable_value -= payout_value;
        }
    }

    return success();
}

bool BundleExecutor::validate_inclusion(
    BundleInclusion const &inclusion,
    uint64_t block_number)
{
    if (block_number < inclusion.min_block_number) {
        return false;
    }

    if (inclusion.max_block_number.has_value() &&
        block_number > inclusion.max_block_number.value()) {
        return false;
    }

    return true;
}

void BundleExecutor::submit_bundle(
    std::vector<BundleTransaction> bundle,
    BlockHeader header,
    BundleInclusion inclusion,
    void (*complete)(BundleResult *, void *user),
    void *user)
{
    // Submit to fiber pool for async execution
    priority_pool_.submit(
        0,  // Priority
        [this, bundle = std::move(bundle), header = std::move(header),
         inclusion = std::move(inclusion), complete, user] {
            // Determine traits and execute
            // This would need proper trait dispatch in production
            auto result = execute_bundle<vm::ethereum_mainnet>(
                Chain{},  // Would need proper chain config
                bundle,
                header,
                inclusion,
                BlockHashBuffer{}  // Would need proper block hash buffer
            );

            // Convert to heap-allocated result for callback
            auto *bundle_result = new BundleResult{};
            if (result.has_value()) {
                *bundle_result = result.assume_value();
            } else {
                bundle_result->success = false;
                bundle_result->error_message = "Bundle execution failed";
            }

            // Call completion handler
            complete(bundle_result, user);
        }
    );
}

// Explicit template instantiations for different trait configurations
template Result<BundleResult> BundleExecutor::execute_bundle<vm::ethereum_mainnet>(
    Chain const &, std::vector<BundleTransaction> const &,
    BlockHeader const &, BundleInclusion const &, BlockHashBuffer const &);

template Result<BundleResult> BundleExecutor::execute_bundle<vm::monad_mainnet>(
    Chain const &, std::vector<BundleTransaction> const &,
    BlockHeader const &, BundleInclusion const &, BlockHashBuffer const &);

template Result<BundleResult> BundleExecutor::execute_bundle<vm::monad_testnet>(
    Chain const &, std::vector<BundleTransaction> const &,
    BlockHeader const &, BundleInclusion const &, BlockHashBuffer const &);

MONAD_NAMESPACE_END