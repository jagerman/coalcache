#pragma once

#include <nlohmann/json.hpp>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "proxycache.hpp"

namespace solcache {

// Selects the built-in request classifier for a route.  Add new chains here as needed.
enum class CacheKind {
    passthrough,   // forward only, never cache (safe default for any new path)
    tron_wallet,   // TRON native HTTP API (method is the URL path segment), raw-body key
    evm_jsonrpc,   // Ethereum-style JSON-RPC (TRON's /jsonrpc, or any EVM chain), id-normalized key
    bitcoin_jsonrpc,  // Bitcoin Core JSON-RPC, single or batch requests, keyed on the whole body
    solana,       // Solana JSON-RPC: getSignatureStatuses coalescing + generic cache (handled by
                   // dedicated CoalCache/ReqCache machinery, not the classify() TTL path)
};

constexpr std::string_view to_string(CacheKind k) {
    switch (k) {
        case CacheKind::passthrough: return "passthrough";
        case CacheKind::tron_wallet: return "tron_wallet";
        case CacheKind::evm_jsonrpc: return "evm_jsonrpc";
        case CacheKind::bitcoin_jsonrpc: return "bitcoin_jsonrpc";
        case CacheKind::solana: return "solana";
    }
    return "?";
}

// Throws std::invalid_argument on an unknown name.
constexpr CacheKind cache_kind_from_string(std::string_view s) {
    if (s == to_string(CacheKind::passthrough))
        return CacheKind::passthrough;
    if (s == to_string(CacheKind::tron_wallet))
        return CacheKind::tron_wallet;
    if (s == to_string(CacheKind::evm_jsonrpc))
        return CacheKind::evm_jsonrpc;
    if (s == to_string(CacheKind::bitcoin_jsonrpc))
        return CacheKind::bitcoin_jsonrpc;
    if (s == to_string(CacheKind::solana))
        return CacheKind::solana;
    throw std::invalid_argument{"unknown route kind: " + std::string{s}};
}

// The result of classifying a request.
struct Disposition {
    bool cacheable = false;   // false => pass through (no cache, no de-duplication)
    std::string key_body;     // normalized body used for the cache key (cacheable only)
    ProxyCache::ttl_fn ttl;   // decides cache lifetime from the eventual response (cacheable only)
    bool stale_ok = false;    // may be served after expiry if the upstream fails: immutable data only
    std::optional<nlohmann::json> id;  // `id` to put in the reply, if key_body leaves it out
};

// Returns the JSON-RPC response `body` with its `id` replaced by `id`.  A cached or coalesced
// response carries the id of whichever request was sent upstream, and clients may reject a reply
// whose id is not their own.  A body that is not a JSON-RPC response is returned unchanged.
std::string with_id(const std::string& body, const nlohmann::json& id);

// Decide how to handle a request: whether it is cacheable, how to key it, and (via the returned
// ttl function) how long to cache the response — including short TTLs for "current state" replies
// and "do not cache" for not-yet-mined transactions.  `path` is the full incoming request path.
Disposition classify(CacheKind kind, std::string_view path, const std::string& body);

}  // namespace solcache
