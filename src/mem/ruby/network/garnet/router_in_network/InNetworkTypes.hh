/*
 * In-network multicast / reduction router: shared metadata types.
 *
 * This header is deliberately free of any gem5/garnet dependency (only the
 * C++ standard library) so the bookkeeping it describes can be unit-tested
 * with a plain host compiler (see tests/router_in_network/).
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INNETWORKTYPES_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INNETWORKTYPES_HH__

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace gem5
{
namespace ruby
{
namespace garnet
{

// Kind of in-network service a flit is requesting at the router it enters.
// Ordinary traffic always carries InNetKind::None, i.e. the stock path.
enum class InNetKind : uint8_t
{
    None = 0,
    Multicast = 1,
    Reduction = 2,
};

// Reduction payload carried INLINE in a flit.  Ruby flits do not carry the
// message data (the Message owns it and is only functionally accessible), so
// an in-network reduction needs an explicit, self-contained payload field.
constexpr int InNetPayloadBytes = 32;

enum class ReductionOp : uint8_t
{
    Sum = 0,
    Prod = 1,
    Min = 2,
    Max = 3,
    BitAnd = 4,
    BitOr = 5,
    BitXor = 6,
};
constexpr int ReductionNumOps = 7;

enum class ReductionType : uint8_t
{
    UInt8 = 0,
    UInt16 = 1,
    UInt32 = 2,
    UInt64 = 3,
    Int8 = 4,
    Int16 = 5,
    Int32 = 6,
    Int64 = 7,
    Float32 = 8,
    Float64 = 9,
};
constexpr int ReductionNumTypes = 10;

inline int
reductionTypeSize(ReductionType t)
{
    switch (t) {
      case ReductionType::UInt8:
      case ReductionType::Int8:
        return 1;
      case ReductionType::UInt16:
      case ReductionType::Int16:
        return 2;
      case ReductionType::UInt32:
      case ReductionType::Int32:
      case ReductionType::Float32:
        return 4;
      case ReductionType::UInt64:
      case ReductionType::Int64:
      case ReductionType::Float64:
        return 8;
    }
    return 0;
}

inline bool
reductionTypeIsFloat(ReductionType t)
{
    return t == ReductionType::Float32 || t == ReductionType::Float64;
}

inline const char *
reductionOpName(ReductionOp op)
{
    switch (op) {
      case ReductionOp::Sum: return "sum";
      case ReductionOp::Prod: return "prod";
      case ReductionOp::Min: return "min";
      case ReductionOp::Max: return "max";
      case ReductionOp::BitAnd: return "and";
      case ReductionOp::BitOr: return "or";
      case ReductionOp::BitXor: return "xor";
    }
    return "?";
}

inline const char *
reductionTypeName(ReductionType t)
{
    switch (t) {
      case ReductionType::UInt8: return "uint8";
      case ReductionType::UInt16: return "uint16";
      case ReductionType::UInt32: return "uint32";
      case ReductionType::UInt64: return "uint64";
      case ReductionType::Int8: return "int8";
      case ReductionType::Int16: return "int16";
      case ReductionType::Int32: return "int32";
      case ReductionType::Int64: return "int64";
      case ReductionType::Float32: return "float32";
      case ReductionType::Float64: return "float64";
    }
    return "?";
}

inline bool
parseReductionOp(const std::string &s, ReductionOp &op)
{
    for (int i = 0; i < ReductionNumOps; i++) {
        if (s == reductionOpName(static_cast<ReductionOp>(i))) {
            op = static_cast<ReductionOp>(i);
            return true;
        }
    }
    return false;
}

inline bool
parseReductionType(const std::string &s, ReductionType &t)
{
    for (int i = 0; i < ReductionNumTypes; i++) {
        if (s == reductionTypeName(static_cast<ReductionType>(i))) {
            t = static_cast<ReductionType>(i);
            return true;
        }
    }
    return false;
}

// Metadata every flit of one contributor payload carries (shared by the
// whole payload: the reducing router keys its operation context on
// (tree_id, reduction_id, epoch) so stale / mixed epochs cannot combine).
struct ReductionPacketMeta
{
    uint32_t tree_id = 0;
    uint64_t reduction_id = 0;
    uint32_t epoch = 0;
    ReductionOp op = ReductionOp::Sum;
    ReductionType dtype = ReductionType::UInt64;
    // flits in ONE contributor's payload
    uint32_t payload_flits = 1;
    // reduced elements per payload flit (<= InNetPayloadBytes / type size)
    uint32_t element_count = 1;
    // Contributor placement inside the operation.  The static tree path
    // (--reduction-tree-config) leaves source_slot < 0 and the unit derives
    // the slot + fan-in from the configured tree.  A producer that knows its
    // operation's contributor set (the trace-replay hook) sets both so one
    // router tree can host many operations with different fan-in widths.
    int32_t source_slot = -1;
    uint32_t num_contributors = 0;   // 0 => tree-derived
    // set by a reducing router when it emits a combined payload
    bool is_result = false;
    // The result may only be emitted once this is cleared/opened: the
    // producer gates the operation when its external dependencies are not
    // clear yet (trace replay: the merge continuation's after deps).  A
    // release that arrives before the first contributor is remembered by
    // the unit.
    bool result_gated = false;
};

// Per-flit reduction metadata.
struct ReductionFlitMeta
{
    uint32_t flit_index = 0;
    uint32_t valid_bytes = 0;
    std::array<uint8_t, InNetPayloadBytes> payload{{0}};
};

// One router's role in one reduction tree (parsed from the
// `--reduction-tree-config` string, port names resolved by the router).
struct ReductionTreeEntry
{
    uint32_t tree_id = 0;
    int rank = 0;                    // root = 0, strictly increasing
    int router = -1;
    int parent_router = -1;          // -1 => this entry is a tree root
    std::string parent_port = "-";   // output port toward the parent
    std::vector<std::string> child_ports;  // input ports of contributors
    bool local_contributor = false;
};

// Parse and validate a reduction tree configuration whose records are
// separated by ';':
//
//   tree=<id>,router=<r>,rank=<n>,parent=<port|->,parent_router=<r|->,
//   children=<p1|p2|...>,local=<0|1>
//   children=* means every non-Local input port of the router.
//
// Ports are resolved by the router (Local/North/South/East/West).  The
// checks performed here are the ones that do not need the topology:
//   * exactly one root (parent_router == -1) per tree_id,
//   * every non-root names a parent router that is in the same tree and has
//     a strictly smaller rank (so parent -> child rank increases), i.e. the
//     per-tree parent graph is acyclic,
//   * a router appears at most once per tree.
// NOTE: a per-tree rank order is NOT a whole-NoC deadlock proof; see
// docs/multicast-reduction-router.md.
inline bool
parseReductionTreeConfig(const std::string &spec,
                         std::vector<ReductionTreeEntry> &out,
                         std::string &err)
{
    out.clear();
    err.clear();
    // Split on ';', ignore empty records.
    size_t pos = 0;
    while (pos <= spec.size()) {
        size_t semi = spec.find(';', pos);
        if (semi == std::string::npos) {
            semi = spec.size();
        }
        std::string rec = spec.substr(pos, semi - pos);
        pos = semi + 1;
        // trim
        size_t b = rec.find_first_not_of(" \t\n\r");
        if (b == std::string::npos) {
            if (semi == spec.size()) {
                break;
            }
            continue;
        }
        size_t e = rec.find_last_not_of(" \t\n\r");
        rec = rec.substr(b, e - b + 1);

        ReductionTreeEntry ent;
        bool have_tree = false, have_router = false, have_rank = false;
        size_t fpos = 0;
        while (fpos <= rec.size()) {
            size_t comma = rec.find(',', fpos);
            if (comma == std::string::npos) {
                comma = rec.size();
            }
            std::string kv = rec.substr(fpos, comma - fpos);
            fpos = comma + 1;
            if (kv.empty()) {
                if (comma == rec.size()) {
                    break;
                }
                continue;
            }
            size_t eq = kv.find('=');
            if (eq == std::string::npos) {
                err = "record '" + rec + "': field '" + kv +
                      "' is not key=value";
                return false;
            }
            const std::string key = kv.substr(0, eq);
            const std::string val = kv.substr(eq + 1);
            if (key == "tree") {
                ent.tree_id = (uint32_t)std::stoul(val);
                have_tree = true;
            } else if (key == "router") {
                ent.router = std::stoi(val);
                have_router = true;
            } else if (key == "rank") {
                ent.rank = std::stoi(val);
                have_rank = true;
            } else if (key == "parent") {
                ent.parent_port = val;
            } else if (key == "parent_router") {
                ent.parent_router = (val == "-" || val.empty())
                                        ? -1 : std::stoi(val);
            } else if (key == "children") {
                ent.child_ports.clear();
                if (val != "-" && !val.empty()) {
                    size_t cpos = 0;
                    while (cpos <= val.size()) {
                        size_t bar = val.find('|', cpos);
                        if (bar == std::string::npos) {
                            bar = val.size();
                        }
                        std::string port = val.substr(cpos, bar - cpos);
                        if (!port.empty()) {
                            ent.child_ports.push_back(port);
                        }
                        if (bar == val.size()) {
                            break;
                        }
                        cpos = bar + 1;
                    }
                }
            } else if (key == "local") {
                ent.local_contributor = (val == "1" || val == "true");
            } else {
                err = "record '" + rec + "': unknown key '" + key + "'";
                return false;
            }
        }
        if (!have_tree || !have_router || !have_rank) {
            err = "record '" + rec +
                  "' must set tree=, router= and rank=";
            return false;
        }
        if (ent.parent_router >= 0 &&
                    (ent.parent_port == "-" || ent.parent_port.empty())) {
            err = "record '" + rec +
                  "': non-root needs parent=<output port>";
            return false;
        }
        if (ent.parent_router < 0 && ent.parent_port != "-" &&
                !ent.parent_port.empty()) {
            err = "record '" + rec +
                  "': root must use parent=-";
            return false;
        }
        out.push_back(ent);
        if (pos > spec.size()) {
            break;
        }
    }

    if (out.empty()) {
        err = "empty reduction tree configuration";
        return false;
    }

    // Structural validation, per tree_id.
    std::vector<uint32_t> trees;
    for (const auto &e : out) {
        bool seen = false;
        for (uint32_t t : trees) {
            if (t == e.tree_id) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            trees.push_back(e.tree_id);
        }
    }
    for (uint32_t t : trees) {
        int roots = 0;
        for (const auto &e : out) {
            if (e.tree_id != t) {
                continue;
            }
            if (e.parent_router < 0) {
                roots++;
            }
            for (const auto &o : out) {
                if (o.tree_id != t || o.router != e.router ||
                    &o == &e) {
                    continue;
                }
                err = "tree " + std::to_string(t) + ": router " +
                      std::to_string(e.router) + " configured twice";
                return false;
            }
        }
        if (roots != 1) {
            err = "tree " + std::to_string(t) + ": expected exactly one "
                  "root, found " + std::to_string(roots);
            return false;
        }
        // rank must strictly increase from parent to child
        for (const auto &e : out) {
            if (e.tree_id != t || e.parent_router < 0) {
                continue;
            }
            const ReductionTreeEntry *par = nullptr;
            for (const auto &o : out) {
                if (o.tree_id == t && o.router == e.parent_router) {
                    par = &o;
                    break;
                }
            }
            if (!par) {
                err = "tree " + std::to_string(t) + ": router " +
                      std::to_string(e.router) + " names parent " +
                      std::to_string(e.parent_router) +
                      " which is not in the tree";
                return false;
            }
            if (par->rank >= e.rank) {
                err = "tree " + std::to_string(t) + ": rank of router " +
                      std::to_string(e.router) + " (" +
                      std::to_string(e.rank) + ") must be greater than its "
                      "parent's rank (" + std::to_string(par->rank) + ")";
                return false;
            }
        }
    }
    return true;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INNETWORKTYPES_HH__
