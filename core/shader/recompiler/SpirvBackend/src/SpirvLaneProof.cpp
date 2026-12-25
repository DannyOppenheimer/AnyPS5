#include "SpirvBackend/SpirvLaneProof.hpp"
#include <algorithm>
#include <stdexcept>

namespace ShaderRecompiler {
namespace {

constexpr std::uint32_t MaxSteps = 6000;
constexpr std::uint32_t AttemptSteps = 400;
constexpr std::uint32_t EvaluationDepth = 8;

}

LaneProof::LaneProof(std::vector<std::uint32_t> immediateDominators) : dominators(std::move(immediateDominators)) {
    nodes.resize(2u);
    for (auto& constant : nodes) {
        constant.kind = Kind::Constant;
        constant.uniform = true;
    }
    depths.assign(dominators.size(), 0u);
    for (std::uint32_t block = 0; block < dominators.size(); ++block) {
        std::uint32_t depth = 0;
        for (auto at = block; dominators[at] != at; at = dominators[at]) {
            if (dominators[at] >= dominators.size() || ++depth > dominators.size()) {
                depth = NoBlock;
                break;
            }
        }
        depths[block] = depth;
    }
}

LaneProof::Node LaneProof::Atom(std::uint32_t block, bool boolean, bool uniform) {
    NodeInfo info;
    info.boolean = boolean;
    info.uniform = uniform;
    info.block = block;
    nodes.push_back(std::move(info));
    return static_cast<Node>(nodes.size() - 1u);
}

LaneProof::Node LaneProof::composite(Kind kind, Node a, Node b, Node c, bool boolean) {
    const auto [found, added] = composites.try_emplace(std::tuple{kind, a, b, c}, static_cast<Node>(nodes.size()));
    if (added) {
        NodeInfo info;
        info.kind = kind;
        info.boolean = boolean;
        info.uniform = nodes[a].uniform && nodes[b].uniform && nodes[c].uniform;
        info.a = a;
        info.b = b;
        info.c = c;
        nodes.push_back(std::move(info));
    }
    return found->second;
}

LaneProof::Node LaneProof::Not(Node value) {
    if (value == False) return True;
    if (value == True) return False;
    if (nodes[value].kind == Kind::Not) return nodes[value].a;
    return composite(Kind::Not, value, False, False, true);
}

LaneProof::Node LaneProof::And(Node left, Node right) {
    if (left == False || right == False || left == Not(right)) return False;
    if (left == True || left == right) return right;
    if (right == True) return left;
    return composite(Kind::And, std::min(left, right), std::max(left, right), False, true);
}

LaneProof::Node LaneProof::Or(Node left, Node right) {
    if (left == True || right == True || left == Not(right)) return True;
    if (left == False || left == right) return right;
    if (right == False) return left;
    return composite(Kind::Or, std::min(left, right), std::max(left, right), False, true);
}

LaneProof::Node LaneProof::Select(Node condition, Node whenTrue, Node whenFalse) {
    if (condition == True || whenTrue == whenFalse) return whenTrue;
    if (condition == False) return whenFalse;
    const bool boolean = nodes[whenTrue].boolean && nodes[whenFalse].boolean;
    if (boolean) {
        if (whenFalse == False) return And(condition, whenTrue);
        if (whenTrue == True) return Or(condition, whenFalse);
        if (whenTrue == False) return And(Not(condition), whenFalse);
        if (whenFalse == True) return Or(Not(condition), whenTrue);
    }
    return composite(Kind::Select, whenTrue, whenFalse, condition, boolean);
}

LaneProof::Node LaneProof::Test(std::uint32_t operation, std::vector<Node> operands) {
    const auto [found, added] = tests.try_emplace(std::pair{operation, operands}, static_cast<Node>(nodes.size()));
    if (added) {
        NodeInfo info;
        info.kind = Kind::Test;
        info.a = operation;
        info.uniform = std::ranges::all_of(operands, [&](Node operand) { return nodes[operand].uniform; });
        info.operands = std::move(operands);
        nodes.push_back(std::move(info));
    }
    return found->second;
}

LaneProof::Node LaneProof::Phi(std::uint32_t block, bool boolean, bool uniform) {
    const auto node = Atom(block, boolean, uniform);
    nodes[node].kind = Kind::Phi;
    return node;
}

void LaneProof::SetEdges(Node phi, std::vector<Edge> edges) {
    if (nodes.at(phi).kind != Kind::Phi) throw std::runtime_error("only a phi of a lane proof has edges");
    blockPhis.try_emplace(nodes[phi].block, phi);
    nodes[phi].edges = std::move(edges);
}

void LaneProof::SetLemma(std::optional<std::pair<Node, Node>> impliesInEveryIteration) {
    lemma = impliesInEveryIteration;
    proven.clear();
}

std::optional<bool> LaneProof::valueOf(const Facts& facts, Node node, std::uint32_t depth) const {
    if (node <= True) return node == True;
    for (const auto& [known, value] : facts) {
        if (known == node) return value;
    }
    if (depth == 0u) return std::nullopt;
    const auto& info = nodes[node];
    switch (info.kind) {
    case Kind::Not: {
        const auto inner = valueOf(facts, info.a, depth - 1u);
        return inner ? std::optional<bool>(!*inner) : std::nullopt;
    }
    case Kind::And:
    case Kind::Or: {
        const bool deciding = info.kind == Kind::Or;
        const auto left = valueOf(facts, info.a, depth - 1u);
        if (left && *left == deciding) return deciding;
        const auto right = valueOf(facts, info.b, depth - 1u);
        if (right && *right == deciding) return deciding;
        return left && right ? std::optional<bool>(!deciding) : std::nullopt;
    }
    case Kind::Select: {
        if (!info.boolean) return std::nullopt;
        if (const auto condition = valueOf(facts, info.c, depth - 1u)) return valueOf(facts, *condition ? info.a : info.b, depth - 1u);
        const auto left = valueOf(facts, info.a, depth - 1u);
        const auto right = left ? valueOf(facts, info.b, depth - 1u) : std::nullopt;
        return left && right && *left == *right ? left : std::nullopt;
    }
    default:
        return std::nullopt;
    }
}

bool LaneProof::assume(Facts& facts, Node node, bool value) {
    if (node <= True) return (node == True) == value;
    for (const auto& [known, held] : facts) {
        if (known == node) return held == value;
    }
    facts.emplace_back(node, value);
    return true;
}

std::optional<LaneProof::Node> LaneProof::chosenOperand(const Facts& facts, Node node) const {
    for (const auto operand : nodes[node].operands) {
        if (nodes[operand].kind == Kind::Select && valueOf(facts, nodes[operand].c, EvaluationDepth)) return operand;
    }
    return std::nullopt;
}

bool LaneProof::propagate(Facts& facts) {
    for (std::size_t before = 0; before != facts.size();) {
        before = facts.size();
        for (std::size_t index = 0; index < facts.size(); ++index) {
            const auto [node, value] = facts[index];
            if (nodes[node].kind == Kind::Test) {
                const auto operand = chosenOperand(facts, node);
                if (!operand) continue;
                const auto chosen = *valueOf(facts, nodes[*operand].c, EvaluationDepth) ? nodes[*operand].a : nodes[*operand].b;
                auto operands = nodes[node].operands;
                std::ranges::replace(operands, *operand, chosen);
                if (!assume(facts, Test(nodes[node].a, std::move(operands)), value)) return false;
                continue;
            }
            const auto& info = nodes[node];
            if (info.kind == Kind::Not) {
                if (!assume(facts, info.a, !value)) return false;
            } else if (info.kind == Kind::And || info.kind == Kind::Or) {
                const bool deciding = info.kind == Kind::Or;
                if (value != deciding) {
                    if (!assume(facts, info.a, value) || !assume(facts, info.b, value)) return false;
                    continue;
                }
                const auto left = valueOf(facts, info.a, EvaluationDepth);
                const auto right = valueOf(facts, info.b, EvaluationDepth);
                if (left && *left != deciding && !assume(facts, info.b, deciding)) return false;
                if (right && *right != deciding && !assume(facts, info.a, deciding)) return false;
            } else if (info.kind == Kind::Select) {
                if (const auto condition = valueOf(facts, info.c, EvaluationDepth)) {
                    if (!assume(facts, *condition ? info.a : info.b, value)) return false;
                    continue;
                }
                const auto left = valueOf(facts, info.a, EvaluationDepth);
                const auto right = valueOf(facts, info.b, EvaluationDepth);
                if (left && *left != value && !assume(facts, info.c, false)) return false;
                if (right && *right != value && !assume(facts, info.c, true)) return false;
            }
        }
        if (lemma) {
            if (const auto premise = valueOf(facts, lemma->first, EvaluationDepth); premise && *premise && !assume(facts, lemma->second, true)) return false;
            if (const auto conclusion = valueOf(facts, lemma->second, EvaluationDepth); conclusion && !*conclusion && !assume(facts, lemma->first, false)) return false;
        }
    }
    return true;
}

std::optional<LaneProof::Node> LaneProof::unresolved(const Facts& facts) const {
    for (const auto& [node, value] : facts) {
        const auto& info = nodes[node];
        if (info.kind == Kind::And || info.kind == Kind::Or) {
            if (value != (info.kind == Kind::Or)) continue;
            const auto left = valueOf(facts, info.a, EvaluationDepth);
            const auto right = valueOf(facts, info.b, EvaluationDepth);
            if ((!left || *left != value) && (!right || *right != value)) return info.a;
        } else if (info.kind == Kind::Select && !valueOf(facts, info.c, EvaluationDepth)) {
            return info.c;
        }
    }
    for (const auto& literal : facts) {
        if (nodes[literal.first].kind != Kind::Test || chosenOperand(facts, literal.first)) continue;
        for (const auto operand : nodes[literal.first].operands) {
            if (nodes[operand].kind == Kind::Select) return nodes[operand].c;
        }
    }
    return std::nullopt;
}

LaneProof::Facts LaneProof::essential(const Facts& facts) const {
    Facts kept;
    for (const auto& literal : facts) {
        const auto& [node, value] = literal;
        const auto& info = nodes[node];
        if (info.kind == Kind::Atom || info.kind == Kind::Phi) {
            kept.push_back(literal);
            continue;
        }
        if (info.kind == Kind::Not) continue;
        if (info.kind == Kind::Test) {
            if (!chosenOperand(facts, node)) kept.push_back(literal);
            continue;
        }
        if (info.kind == Kind::Select) {
            if (!valueOf(facts, info.c, EvaluationDepth)) kept.push_back(literal);
            continue;
        }
        if (value != (info.kind == Kind::Or)) continue;
        const auto left = valueOf(facts, info.a, EvaluationDepth);
        const auto right = valueOf(facts, info.b, EvaluationDepth);
        if ((!left || *left != value) && (!right || *right != value)) kept.push_back(literal);
    }
    return kept;
}

bool LaneProof::strictlyDominates(std::uint32_t above, std::uint32_t below) const {
    if (above >= dominators.size() || below >= dominators.size() || depths[above] == NoBlock || depths[below] == NoBlock || depths[above] >= depths[below]) return false;
    while (depths[below] > depths[above]) below = dominators[below];
    return above == below;
}

bool LaneProof::available(Node node, std::uint32_t block, bool ownPhis) const {
    std::set<Node> seen;
    return available(node, block, ownPhis, seen);
}

bool LaneProof::available(Node node, std::uint32_t block, bool ownPhis, std::set<Node>& seen) const {
    if (!seen.insert(node).second) return true;
    const auto& info = nodes[node];
    switch (info.kind) {
    case Kind::Constant: return true;
    case Kind::Not: return available(info.a, block, ownPhis, seen);
    case Kind::And:
    case Kind::Or: return available(info.a, block, ownPhis, seen) && available(info.b, block, ownPhis, seen);
    case Kind::Select: return available(info.a, block, ownPhis, seen) && available(info.b, block, ownPhis, seen) && available(info.c, block, ownPhis, seen);
    case Kind::Test: return std::ranges::all_of(info.operands, [&](Node operand) { return available(operand, block, ownPhis, seen); });
    case Kind::Phi:
        if (info.block == block) return ownPhis;
        [[fallthrough]];
    default: return info.block == NoBlock || strictlyDominates(info.block, block);
    }
}

std::optional<LaneProof::Node> LaneProof::onEdge(Node node, std::uint32_t block, std::uint32_t from, std::map<Node, std::optional<Node>>& mapped) {
    if (node <= True) return node;
    if (const auto found = mapped.find(node); found != mapped.end()) return found->second;
    const auto kind = nodes[node].kind;
    const auto a = nodes[node].a;
    const auto b = nodes[node].b;
    const auto c = nodes[node].c;
    std::optional<Node> result;
    if (kind == Kind::Test) {
        auto operands = nodes[node].operands;
        bool every = true;
        for (auto& operand : operands) {
            const auto moved = onEdge(operand, block, from, mapped);
            every &= moved.has_value();
            operand = moved.value_or(False);
        }
        if (every) result = Test(a, std::move(operands));
    } else if (kind == Kind::Atom || kind == Kind::Phi) {
        if (kind == Kind::Phi && nodes[node].block == block) {
            const auto edge = std::ranges::find(nodes[node].edges, from, &Edge::from);
            if (edge != nodes[node].edges.end()) result = edge->value;
        } else if (available(node, block, false)) {
            result = node;
        }
    } else {
        const auto left = onEdge(a, block, from, mapped);
        const auto right = kind == Kind::Not ? left : onEdge(b, block, from, mapped);
        const auto condition = kind == Kind::Select ? onEdge(c, block, from, mapped) : left;
        if (left && right && condition) result = kind == Kind::Not ? Not(*left) : kind == Kind::And ? And(*left, *right) : kind == Kind::Or ? Or(*left, *right) : Select(*condition, *left, *right);
    }
    mapped.emplace(node, result);
    return result;
}

std::uint32_t LaneProof::deeper(std::uint32_t left, std::uint32_t right) const {
    if (left == NoBlock) return right;
    return right == NoBlock || depths[left] >= depths[right] ? left : right;
}

std::uint32_t LaneProof::deepestPhi(Node node) {
    if (nodes[node].deepest) return *nodes[node].deepest;
    const auto& info = nodes[node];
    std::uint32_t block = NoBlock;
    if (info.kind == Kind::Phi) {
        if (info.block < depths.size() && depths[info.block] != NoBlock && !info.edges.empty()) block = info.block;
    } else if (info.kind == Kind::Test) {
        const auto operands = info.operands;
        for (const auto operand : operands) block = deeper(block, deepestPhi(operand));
    } else if (info.kind != Kind::Atom && info.kind != Kind::Constant) {
        block = deepestPhi(info.a);
        if (info.kind != Kind::Not) block = deeper(block, deepestPhi(info.b));
        if (info.kind == Kind::Select) block = deeper(block, deepestPhi(info.c));
    }
    nodes[node].deepest = block;
    return block;
}

const std::vector<LaneProof::Edge>& LaneProof::edgesInto(std::uint32_t block) const {
    return nodes[blockPhis.at(block)].edges;
}

bool LaneProof::loops(std::uint32_t block) const {
    return std::ranges::any_of(edgesInto(block), [&](const Edge& edge) { return edge.from == block || strictlyDominates(block, edge.from); });
}

bool LaneProof::covers(const Facts& facts, const Facts& weaker) const {
    return std::ranges::all_of(weaker, [&](const Literal& literal) {
        const auto value = valueOf(facts, literal.first, EvaluationDepth);
        return value && *value == literal.second;
    });
}

bool LaneProof::spend(std::uint32_t depth) {
    if (steps == 0u || depth > MaxDepth) return false;
    --steps;
    return true;
}

bool LaneProof::hopeless(const Question& question) const {
    const auto found = failed.find(question);
    return found != failed.end() && found->second >= steps;
}

void LaneProof::giveUp(const Question& question, std::uint32_t budget) {
    auto& tried = failed[question];
    tried = std::max(tried, steps != 0u ? MaxSteps : budget);
}

template<typename TAttempt>
bool LaneProof::attempt(TAttempt&& prove) {
    const auto before = steps;
    steps = std::min(steps, AttemptSteps);
    const auto given = steps;
    const bool holds = prove();
    steps = before - (given - steps);
    return holds;
}

bool LaneProof::split(const Facts& facts, Node on, std::uint32_t depth) {
    for (const bool value : {true, false}) {
        auto assumed = facts;
        if (assume(assumed, on, value) && !refute(std::move(assumed), depth + 1u)) return false;
    }
    return true;
}

bool LaneProof::refute(Facts facts, std::uint32_t depth) {
    std::ranges::sort(facts);
    const Question key{False, False, facts};
    if (proven.contains(key)) return true;
    if (hopeless(key)) return false;
    const auto budget = steps;
    const auto before = std::exchange(relied, {});
    const bool holds = refuteOnce(std::move(facts), depth);
    if (holds && relied.none()) proven.insert(key);
    relied = holds ? relied | before : before;
    if (!holds) giveUp(key, budget);
    return holds;
}

bool LaneProof::equal(Node left, Node right, Facts facts, std::uint32_t depth) {
    if (left == right) return true;
    std::ranges::sort(facts);
    const Question key{std::min(left, right), std::max(left, right), facts};
    if (proven.contains(key)) return true;
    if (hopeless(key)) return false;
    const auto budget = steps;
    const auto before = std::exchange(relied, {});
    bool holds = equalOnce(left, right, facts, depth);
    if (!holds) {
        relied.reset();
        holds = !facts.empty() && refute(std::move(facts), depth + 1u);
    }
    if (holds && relied.none()) proven.insert(key);
    relied = holds ? relied | before : before;
    if (!holds) giveUp(key, budget);
    return holds;
}

bool LaneProof::refuteOnce(Facts facts, std::uint32_t depth) {
    if (!spend(depth)) return false;
    if (!propagate(facts)) return true;
    const auto kept = essential(facts);
    std::uint32_t block = NoBlock;
    for (const auto& literal : kept) block = deeper(block, deepestPhi(literal.first));
    const auto pending = unresolved(facts);
    if (pending && (block == NoBlock || !std::ranges::all_of(kept, [&](const Literal& literal) {
            const auto kind = nodes[literal.first].kind;
            return kind == Kind::Atom || kind == Kind::Phi || available(literal.first, block, true);
        }))) return split(facts, *pending, depth);
    if (block == NoBlock) return false;
    for (const auto& claim : open) {
        if (claim.block != block || claim.left != claim.right || !covers(facts, claim.facts)) continue;
        relied.set(static_cast<std::size_t>(&claim - open.data()));
        return true;
    }
    Facts outside;
    if (loops(block)) {
        Facts inside;
        for (const auto& literal : kept) (available(literal.first, block, false) ? outside : inside).push_back(literal);
        if (inside.size() > 1u) {
            for (const auto& literal : inside) {
                auto single = outside;
                single.push_back(literal);
                if (attempt([&] { return refute(std::move(single), depth + 1u); })) return true;
            }
        }
    }
    if (refuteInto(block, kept, depth)) return true;
    if (!outside.empty() && outside.size() < kept.size() && attempt([&] { return refute(outside, depth + 1u); })) return true;
    return pending && split(facts, *pending, depth);
}

bool LaneProof::refuteInto(std::uint32_t block, const Facts& kept, std::uint32_t depth) {
    open.push_back({block, False, False, kept});
    bool all = true;
    const auto edges = edgesInto(block);
    for (const auto& edge : edges) {
        std::map<Node, std::optional<Node>> mapped;
        Facts before;
        bool possible = true;
        for (const auto& [node, value] : kept) {
            const auto moved = onEdge(node, block, edge.from, mapped);
            if (moved && !assume(before, *moved, value)) {
                possible = false;
                break;
            }
        }
        if (possible && !refute(std::move(before), depth + 1u)) {
            all = false;
            break;
        }
    }
    close();
    return all;
}

bool LaneProof::equalOnce(Node left, Node right, Facts facts, std::uint32_t depth) {
    if (!spend(depth)) return false;
    if (!propagate(facts)) return true;
    if (nodes[left].boolean && nodes[right].boolean) {
        for (const bool value : {true, false}) {
            auto differs = facts;
            if (assume(differs, left, value) && assume(differs, right, !value) && !refute(std::move(differs), depth + 1u)) return false;
        }
        return true;
    }
    for (auto* side : {&left, &right}) {
        while (nodes[*side].kind == Kind::Select) {
            const auto condition = valueOf(facts, nodes[*side].c, EvaluationDepth);
            if (!condition) break;
            *side = *condition ? nodes[*side].a : nodes[*side].b;
        }
    }
    if (left == right) return true;
    for (const bool first : {true, false}) {
        const auto side = first ? left : right;
        if (nodes[side].kind != Kind::Select) continue;
        const auto condition = nodes[side].c;
        for (const bool value : {true, false}) {
            const auto chosen = value ? nodes[side].a : nodes[side].b;
            auto assumed = facts;
            if (!assume(assumed, condition, value) || chosen == (first ? right : left)) continue;
            if (!attempt([&] { return refute(assumed, depth + 1u); }) && !equal(first ? chosen : left, first ? right : chosen, std::move(assumed), depth + 1u)) return false;
        }
        return true;
    }
    const auto kept = essential(facts);
    auto block = deeper(deepestPhi(left), deepestPhi(right));
    if (block == NoBlock) return false;
    for (const auto& literal : kept) block = deeper(block, deepestPhi(literal.first));
    for (const auto& claim : open) {
        if (claim.block != block || claim.left != left || claim.right != right || !covers(facts, claim.facts)) continue;
        relied.set(static_cast<std::size_t>(&claim - open.data()));
        return true;
    }
    if (loops(block)) {
        Facts outside;
        std::ranges::copy_if(kept, std::back_inserter(outside), [&](const Literal& literal) { return available(literal.first, block, false); });
        const bool settled = available(left, block, false) && available(right, block, false);
        if ((settled || outside.size() < kept.size()) && attempt([&] { return equal(left, right, outside, depth + 1u); })) return true;
        if (kept.size() - outside.size() > 1u) {
            for (const auto& literal : kept) {
                if (std::ranges::find(outside, literal) != outside.end()) continue;
                auto single = outside;
                single.push_back(literal);
                if (attempt([&] { return equal(left, right, std::move(single), depth + 1u); })) return true;
            }
        }
    }
    return equalInto(block, left, right, kept, depth);
}

bool LaneProof::equalInto(std::uint32_t block, Node left, Node right, const Facts& kept, std::uint32_t depth) {
    open.push_back({block, left, right, kept});
    bool all = true;
    const auto edges = edgesInto(block);
    for (const auto& edge : edges) {
        std::map<Node, std::optional<Node>> mapped;
        Facts before;
        bool possible = true;
        for (const auto& [node, value] : kept) {
            const auto moved = onEdge(node, block, edge.from, mapped);
            if (moved && !assume(before, *moved, value)) {
                possible = false;
                break;
            }
        }
        if (!possible) continue;
        const auto movedLeft = onEdge(left, block, edge.from, mapped);
        const auto movedRight = onEdge(right, block, edge.from, mapped);
        if (movedLeft && movedRight ? !equal(*movedLeft, *movedRight, std::move(before), depth + 1u) : !refute(std::move(before), depth + 1u)) {
            all = false;
            break;
        }
    }
    close();
    return all;
}

std::optional<LaneProof::Node> LaneProof::OnEdge(Node value, std::uint32_t block, std::uint32_t from) {
    std::map<Node, std::optional<Node>> mapped;
    return onEdge(value, block, from, mapped);
}

bool LaneProof::Available(Node value, std::uint32_t block, bool ownPhis) const {
    return available(value, block, ownPhis);
}

bool LaneProof::Dominates(std::uint32_t above, std::uint32_t below) const {
    return above == below || strictlyDominates(above, below);
}

std::vector<LaneProof::Node> LaneProof::BooleanParts(Node value) const {
    std::vector<Node> parts;
    std::set<Node> seen;
    std::vector<Node> pending{value};
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        const auto& info = nodes[node];
        if (node <= True || !info.boolean || !seen.insert(node).second) continue;
        parts.push_back(node);
        if (info.kind == Kind::Atom || info.kind == Kind::Phi) continue;
        pending.push_back(info.a);
        if (info.kind != Kind::Not) pending.push_back(info.b);
        if (info.kind == Kind::Select) pending.push_back(info.c);
    }
    return parts;
}

std::vector<LaneProof::Literal> LaneProof::UniformParts(Node value) {
    std::vector<Literal> parts;
    for (const auto part : BooleanParts(value)) {
        if (!nodes[part].uniform || nodes[part].kind == Kind::Not) continue;
        for (const bool holds : {true, false}) {
            begin();
            Facts facts{{value, true}};
            if (assume(facts, part, !holds) && !attempt([&] { return refute(facts, 0u); })) continue;
            parts.emplace_back(part, holds);
            break;
        }
    }
    return parts;
}

bool LaneProof::Mentions(Node value, Node part, std::uint32_t stopBlock) const {
    std::set<Node> seen;
    std::vector<Node> pending{value};
    while (!pending.empty()) {
        const auto node = pending.back();
        pending.pop_back();
        if (node == part) return true;
        if (node <= True || !seen.insert(node).second) continue;
        const auto& info = nodes[node];
        if (info.kind == Kind::Phi && info.block != stopBlock) {
            for (const auto& edge : info.edges) pending.push_back(edge.value);
        } else if (info.kind == Kind::Select) {
            pending.insert(pending.end(), {info.a, info.b});
        }
    }
    return false;
}

void LaneProof::close() {
    open.pop_back();
    relied.reset(open.size());
}

void LaneProof::begin() {
    if (lemma || proven.size() > 4096u) proven.clear();
    relied.reset();
    steps = MaxSteps;
    open.clear();
    failed.clear();
}

bool LaneProof::Refute(std::span<const Literal> facts) {
    begin();
    Facts assumed;
    for (const auto& [node, value] : facts) {
        if (!assume(assumed, node, value)) return true;
    }
    return refute(std::move(assumed), 0u);
}

bool LaneProof::Implies(Node premise, Node conclusion) {
    const Literal facts[]{{premise, true}, {conclusion, false}};
    return Refute(facts);
}

bool LaneProof::Equal(Node left, Node right, std::span<const Literal> facts) {
    begin();
    Facts assumed;
    for (const auto& [node, value] : facts) {
        if (!assume(assumed, node, value)) return true;
    }
    if (left == right) return true;
    if (!assumed.empty()) {
        if (attempt([&] { return refute(assumed, 0u); })) return true;
        std::ranges::sort(assumed);
        giveUp({False, False, assumed}, MaxSteps);
    }
    return equal(left, right, std::move(assumed), 0u);
}

}
