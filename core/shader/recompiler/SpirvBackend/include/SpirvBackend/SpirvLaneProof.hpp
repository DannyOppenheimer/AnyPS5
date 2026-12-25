#ifndef CORE_SHADER_RECOMPILER_SPIRVLANEPROOF_HPP
#define CORE_SHADER_RECOMPILER_SPIRVLANEPROOF_HPP

#include <bitset>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <tuple>
#include <utility>
#include <vector>

namespace ShaderRecompiler {

class LaneProof {
public:
    using Node = std::uint32_t;
    using Literal = std::pair<Node, bool>;
    static constexpr Node False = 0u;
    static constexpr Node True = 1u;
    static constexpr std::uint32_t NoBlock = ~std::uint32_t{0};

    struct Edge {
        std::uint32_t from = NoBlock;
        Node value = False;
    };

    explicit LaneProof(std::vector<std::uint32_t> immediateDominators);

    [[nodiscard]] Node Atom(std::uint32_t block, bool boolean, bool uniform = false);
    [[nodiscard]] Node Not(Node value);
    [[nodiscard]] Node And(Node left, Node right);
    [[nodiscard]] Node Or(Node left, Node right);
    [[nodiscard]] Node Select(Node condition, Node whenTrue, Node whenFalse);
    [[nodiscard]] Node Test(std::uint32_t operation, std::vector<Node> operands);
    [[nodiscard]] Node Phi(std::uint32_t block, bool boolean, bool uniform = false);
    void SetEdges(Node phi, std::vector<Edge> edges);
    void SetLemma(std::optional<std::pair<Node, Node>> impliesInEveryIteration);

    [[nodiscard]] bool Refute(std::span<const Literal> facts);
    [[nodiscard]] std::optional<Node> OnEdge(Node value, std::uint32_t block, std::uint32_t from);
    [[nodiscard]] bool Available(Node value, std::uint32_t block, bool ownPhis) const;
    [[nodiscard]] bool Dominates(std::uint32_t above, std::uint32_t below) const;
    [[nodiscard]] std::vector<Node> BooleanParts(Node value) const;
    [[nodiscard]] std::vector<Literal> UniformParts(Node value);
    [[nodiscard]] bool Mentions(Node value, Node part, std::uint32_t stopBlock) const;
    [[nodiscard]] bool Implies(Node premise, Node conclusion);
    [[nodiscard]] bool Equal(Node left, Node right, std::span<const Literal> facts);

private:
    enum class Kind : std::uint8_t { Constant, Atom, Not, And, Or, Select, Test, Phi };
    struct NodeInfo {
        Kind kind = Kind::Atom;
        bool boolean = true;
        bool uniform = false;
        std::uint32_t block = NoBlock;
        Node a = False;
        Node b = False;
        Node c = False;
        std::vector<Edge> edges;
        std::vector<Node> operands;
        std::optional<std::uint32_t> deepest;
    };
    using Facts = std::vector<Literal>;
    struct Claim {
        std::uint32_t block = NoBlock;
        Node left = False;
        Node right = False;
        Facts facts;
    };

    [[nodiscard]] Node composite(Kind kind, Node a, Node b, Node c, bool boolean);
    [[nodiscard]] std::optional<bool> valueOf(const Facts& facts, Node node, std::uint32_t depth) const;
    [[nodiscard]] static bool assume(Facts& facts, Node node, bool value);
    [[nodiscard]] std::optional<Node> chosenOperand(const Facts& facts, Node node) const;
    [[nodiscard]] bool propagate(Facts& facts);
    [[nodiscard]] std::optional<Node> unresolved(const Facts& facts) const;
    [[nodiscard]] Facts essential(const Facts& facts) const;
    [[nodiscard]] bool strictlyDominates(std::uint32_t above, std::uint32_t below) const;
    [[nodiscard]] bool available(Node node, std::uint32_t block, bool ownPhis) const;
    [[nodiscard]] bool available(Node node, std::uint32_t block, bool ownPhis, std::set<Node>& seen) const;
    [[nodiscard]] std::optional<Node> onEdge(Node node, std::uint32_t block, std::uint32_t from, std::map<Node, std::optional<Node>>& mapped);
    [[nodiscard]] std::uint32_t deeper(std::uint32_t left, std::uint32_t right) const;
    [[nodiscard]] std::uint32_t deepestPhi(Node node);
    [[nodiscard]] const std::vector<Edge>& edgesInto(std::uint32_t block) const;
    [[nodiscard]] bool loops(std::uint32_t block) const;
    [[nodiscard]] bool covers(const Facts& facts, const Facts& weaker) const;
    [[nodiscard]] bool refute(Facts facts, std::uint32_t depth);
    [[nodiscard]] bool equal(Node left, Node right, Facts facts, std::uint32_t depth);
    [[nodiscard]] bool refuteOnce(Facts facts, std::uint32_t depth);
    [[nodiscard]] bool equalOnce(Node left, Node right, Facts facts, std::uint32_t depth);
    void begin();
    void close();
    static constexpr std::uint32_t MaxDepth = 160;
    using Reliance = std::bitset<MaxDepth + 2u>;
    using Question = std::tuple<Node, Node, Facts>;
    [[nodiscard]] bool refuteInto(std::uint32_t block, const Facts& kept, std::uint32_t depth);
    [[nodiscard]] bool equalInto(std::uint32_t block, Node left, Node right, const Facts& kept, std::uint32_t depth);
    template<typename TAttempt>
    [[nodiscard]] bool attempt(TAttempt&& prove);
    [[nodiscard]] bool split(const Facts& facts, Node on, std::uint32_t depth);
    [[nodiscard]] bool spend(std::uint32_t depth);
    [[nodiscard]] bool hopeless(const Question& question) const;
    void giveUp(const Question& question, std::uint32_t budget);

    std::vector<NodeInfo> nodes;
    std::vector<std::uint32_t> dominators;
    std::vector<std::uint32_t> depths;
    std::map<std::tuple<Kind, Node, Node, Node>, Node> composites;
    std::map<std::uint32_t, Node> blockPhis;
    std::optional<std::pair<Node, Node>> lemma;
    std::vector<Claim> open;
    std::map<Question, std::uint32_t> failed;
    std::set<Question> proven;
    std::map<std::pair<std::uint32_t, std::vector<Node>>, Node> tests;
    Reliance relied;
    std::uint32_t steps = 0;
};

}

#endif
