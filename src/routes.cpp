#include "routes.hpp"

#include <chrono>
#include <nlohmann/json.hpp>
#include <oxen/log.hpp>
#include <oxen/log/format.hpp>
#include <unordered_set>
#include <utility>

using namespace std::chrono_literals;
using namespace oxen::log::literals;

namespace solcache {

namespace log = oxen::log;
static auto cat = log::Cat("routes");

namespace {

    // Warn — once per distinct (surface, method) — about a method we have no explicit caching
    // policy for, so an operator notices it and decides whether it should be cached or stay
    // passthrough.  classify() runs only on the single uWS handler thread, so the dedup set needs
    // no lock.
    void warn_unrecognized(std::string_view surface, std::string_view method) {
        static std::unordered_set<std::string> seen;
        if (seen.emplace("{}:{}"_format(surface, method)).second)
            log::warning(
                    cat,
                    "No caching policy for {} method '{}'; passing through.  Decide whether it "
                    "should be cached and add it to the appropriate list in routes.cpp.",
                    surface,
                    method);
    }

    // Default cache lifetimes.  Block-pinned / immutable data never changes, so its TTL is bounded
    // only by memory (see ProxyCache stale-grace) — kept long to maximise the hit rate, which for
    // the historical wallet calls is what keeps us under a provider's free tier.
    constexpr std::chrono::milliseconds TTL_IMMUTABLE = 2h;
    constexpr std::chrono::milliseconds TTL_CHAINID = 24h;
    // Chain head (eth_blockNumber): a few seconds stale is harmless — witnessing runs ~19 blocks
    // (~57s) behind the tip, and broadcasts get their ref-block fresh from triggersmartcontract.
    // 10s collapses many validators' head polls to ~one upstream call per interval.
    constexpr std::chrono::milliseconds TTL_HEAD = 10s;

    ProxyCache::ttl_fn const_ttl(std::chrono::milliseconds t) {
        return [t](int, const std::string&) { return t; };
    }

    // Cache only when the JSON-RPC `result` is present (non-null): a not-yet-mined tx returns null
    // and must not be cached long, or we'd keep serving "missing" after it appears.
    ProxyCache::ttl_fn ttl_if_result_present(std::chrono::milliseconds t) {
        return [t](int, const std::string& body) -> std::chrono::milliseconds {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.contains("result") && !j.at("result").is_null())
                    return t;
            } catch (...) {
            }
            return 0ms;
        };
    }

    // Same idea for the native wallet API, which returns an empty object {} for a missing tx.
    ProxyCache::ttl_fn ttl_if_nonempty(std::chrono::milliseconds t) {
        return [t](int, const std::string& body) -> std::chrono::milliseconds {
            try {
                auto j = nlohmann::json::parse(body);
                if (j.is_object() && !j.empty())
                    return t;
            } catch (...) {
            }
            return 0ms;
        };
    }

    // Methods the Chainflip engine issues on the EVM JSON-RPC surface that are deliberately *not*
    // cached: current-state contract reads (eth_call — address checker, Arbitrum node interface),
    // the shared broadcaster's nonce (eth_getTransactionCount), fee/gas queries, balances, and
    // writes (eth_sendRawTransaction).  Listed explicitly so an unrecognized method warns instead
    // of silently passing through.
    const std::unordered_set<std::string_view> jsonrpc_passthrough = {
            "eth_call",
            "eth_estimateGas",
            "eth_feeHistory",
            "eth_gasPrice",
            "eth_maxPriorityFeePerGas",
            "eth_getTransactionCount",
            "eth_getBalance",
            "eth_sendRawTransaction",
    };

    // Likewise for the java-tron native wallet API: simulations (triggerconstantcontract,
    // estimateenergy), and writes (triggersmartcontract, broadcasttransaction).
    const std::unordered_set<std::string_view> wallet_passthrough = {
            "triggerconstantcontract",
            "triggersmartcontract",
            "estimateenergy",
            "broadcasttransaction",
    };

    // Methods the Chainflip engine issues on the Bitcoin Core surface that are deliberately *not*
    // cached: fee estimation, the mempool, and writes.
    const std::unordered_set<std::string_view> bitcoin_passthrough = {
            "estimatesmartfee",
            "getmempoolinfo",
            "getrawmempool",
            "getmempoolentry",
            "sendrawtransaction",
    };

    // Returns the requests of a JSON-RPC body as an array: a batch as is, a single request wrapped.
    nlohmann::json as_batch(nlohmann::json j) {
        return j.is_array() ? std::move(j) : nlohmann::json::array({std::move(j)});
    }

    // Bitcoin Core answers a batch with 200 even when individual calls fail, so each element must
    // have a non-null result and no error for the response to be cached.
    ProxyCache::ttl_fn ttl_if_all_results(std::chrono::milliseconds t) {
        return [t](int, const std::string& body) -> std::chrono::milliseconds {
            try {
                auto replies = as_batch(nlohmann::json::parse(body));
                for (const auto& r : replies)
                    if (!r.is_object() || r.value("result", nlohmann::json{}).is_null() ||
                        !r.value("error", nlohmann::json{}).is_null())
                        return 0ms;
                return replies.empty() ? 0ms : t;
            } catch (...) {
                return 0ms;
            }
        };
    }

    // The engine sends every Bitcoin call as a batch whose ids are the positions in the batch, so
    // identical requests from different engines have identical bodies.  The ids therefore stay in
    // the key: the cached body is replayed verbatim, and its ids must match the request's.
    Disposition classify_bitcoin_jsonrpc(const std::string& body) {
        Disposition d;
        try {
            auto requests = as_batch(nlohmann::json::parse(body));
            if (requests.empty())
                return d;
            // A batch is cached only if every call in it is, for the shortest of their lifetimes.
            bool immutable = true;
            for (const auto& r : requests) {
                auto method = r.value("method", std::string{});
                auto params = r.value("params", nlohmann::json::array());
                // A block identified by hash never changes; by height it can be reorged away.
                bool by_hash = params.is_array() && !params.empty() && params[0].is_string();
                if ((method == "getblock" || method == "getblockheader" ||
                     method == "getblockstats") &&
                    by_hash)
                    continue;
                if (method == "getblockhash" || method == "getbestblockhash" ||
                    method == "getblockchaininfo") {
                    immutable = false;
                    continue;
                }
                if (!method.empty() && !bitcoin_passthrough.contains(method))
                    warn_unrecognized("bitcoin_jsonrpc", method);
                return d;
            }
            d.cacheable = true;
            d.key_body = requests.dump();
            d.ttl = ttl_if_all_results(immutable ? TTL_IMMUTABLE : TTL_HEAD);
            d.stale_ok = immutable;
        } catch (...) {
            return {};  // malformed request => pass through
        }
        return d;
    }

    Disposition classify_jsonrpc(const std::string& body) {
        Disposition d;
        std::string method;
        nlohmann::json j, params;
        try {
            j = nlohmann::json::parse(body);
            // A request without an id is a notification, whose response (if any) cannot be reused
            // to answer a normal request.
            if (!j.contains("id"))
                return d;
            method = j.value("method", "");
            if (j.contains("params"))
                params = j.at("params");
        } catch (...) {
            return d;  // unparseable => pass through
        }

        auto cache_with = [&](ProxyCache::ttl_fn fn, bool stale_ok = true) {
            d.cacheable = true;
            // Zero the id in the key so that requests differing only by id share a cache entry.
            d.id = std::exchange(j["id"], 0);
            d.key_body = j.dump();
            d.ttl = std::move(fn);
            d.stale_ok = stale_ok;
        };

        if (method == "eth_chainId")
            cache_with(const_ttl(TTL_CHAINID));
        else if (method == "eth_blockNumber")
            cache_with(const_ttl(TTL_HEAD), false);
        else if (method == "eth_getLogs" || method == "eth_getBlockByHash" ||
                 method == "eth_getTransactionByHash")
            cache_with(const_ttl(TTL_IMMUTABLE));
        else if (method == "eth_getBlockByNumber") {
            // An explicit block number is immutable; a tag such as "latest" or "finalized" refers to
            // a block that changes as the chain advances.
            bool by_number = params.is_array() && !params.empty() && params[0].is_string() &&
                             params[0].get<std::string>().starts_with("0x");
            cache_with(const_ttl(by_number ? TTL_IMMUTABLE : TTL_HEAD), by_number);
        } else if (method == "eth_getTransactionReceipt")
            cache_with(ttl_if_result_present(TTL_IMMUTABLE));
        // Current-state reads, fee/gas queries, simulations and writes — must never be cached.
        // (eth_getTransactionCount in particular: caching a shared broadcaster's pending nonce
        // would manufacture nonce collisions.)  Anything outside both lists is unexpected on this
        // surface: pass it through but warn so we revisit whether it should be cached.
        else if (!method.empty() && !jsonrpc_passthrough.contains(method))
            warn_unrecognized("evm_jsonrpc", method);
        return d;
    }

    Disposition classify_wallet(std::string_view path, const std::string& body) {
        Disposition d;
        // The wallet method is the final path segment, e.g. /wallet/getblockbalance.
        auto method = path.substr(path.find_last_of('/') + 1);
        if (auto q = method.find('?'); q != std::string_view::npos)
            method = method.substr(0, q);

        auto cache_with = [&](ProxyCache::ttl_fn fn) {
            d.cacheable = true;
            d.key_body = body;  // wallet bodies have no id to normalize
            d.ttl = std::move(fn);
            d.stale_ok = true;
        };

        if (method == "getblockbalance")
            cache_with(const_ttl(TTL_IMMUTABLE));  // the historical/archive call
        else if (method == "gettransactionbyid" || method == "gettransactioninfobyid")
            cache_with(ttl_if_nonempty(TTL_IMMUTABLE));
        else if (!method.empty() && !wallet_passthrough.contains(method))
            warn_unrecognized("tron_wallet", method);
        return d;
    }

}  // namespace

std::string with_id(const std::string& body, const nlohmann::json& id) {
    try {
        // ordered_json keeps the upstream's field order.
        auto j = nlohmann::ordered_json::parse(body);
        if (!j.is_object() || !j.contains("id"))
            return body;
        j["id"] = id;
        return j.dump();
    } catch (const nlohmann::json::exception&) {
        return body;
    }
}

Disposition classify(CacheKind kind, std::string_view path, const std::string& body) {
    switch (kind) {
        case CacheKind::evm_jsonrpc: return classify_jsonrpc(body);
        case CacheKind::bitcoin_jsonrpc: return classify_bitcoin_jsonrpc(body);
        case CacheKind::tron_wallet: return classify_wallet(path, body);
        case CacheKind::solana:       // handled by dedicated CoalCache/ReqCache, not here
        case CacheKind::passthrough: break;
    }
    return {};  // passthrough
}

}  // namespace solcache
