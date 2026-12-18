#include "gpu/glsl/Checker.h"

#include "gpu/glsl/Layout.h"

#include <algorithm>

namespace sashfold::gpu::glsl {

namespace {

// The variable an expression is a part of, when it is a part of one.
Variable* root_variable(Expr const* expr)
{
    while (expr->kind == ExprKind::Index || expr->kind == ExprKind::Field || expr->kind == ExprKind::Swizzle)
        expr = expr->args[0];
    return expr->kind == ExprKind::Variable ? expr->variable : nullptr;
}

class Checker {
public:
    Checker(ShaderData& shader, Log& log)
        : m_shader(shader)
        , m_log(log)
    {
    }

    void run();

private:
    void recursion();
    void reach();
    void limit_statement(Stmt const* statement);
    void limit_for(Stmt const* statement);
    void limit_expression(Expr const* expr);
    bool is_loop_index(Variable const* variable) const
    {
        return variable && std::find(m_loop_indices.begin(), m_loop_indices.end(), variable) != m_loop_indices.end();
    }
    bool constant_index(Expr const* expr) const;
    void use_statement(Stmt const* statement);
    void use_expression(Expr const* expr);
    void uniform_limit();

    ShaderData& m_shader;
    Log& m_log;
    std::vector<Variable const*> m_loop_indices;
};

void Checker::run()
{
    recursion();
    if (m_log.errors())
        return;
    reach();
    // GLSL ES 1.00 is held to what its appendix requires of every
    // implementation and no more: loops whose length is known, and indices
    // that are constants or made of loop indices.
    if (m_shader.m_version == 100) {
        for (Function const* function : m_shader.functions) {
            if (function->body)
                limit_statement(function->body);
        }
    }
    for (Variable& variable : m_shader.variables)
        variable.used = false;
    for (Variable const* variable : m_shader.globals) {
        if (variable->initializer)
            use_expression(variable->initializer);
    }
    for (Function const* function : m_shader.functions) {
        if (function->reached && function->body)
            use_statement(function->body);
    }
    for (Block* block : m_shader.blocks) {
        block->used = block->variable && block->variable->used;
        for (Variable const* member : block->members)
            block->used = block->used || member->used;
    }
    if (m_log.errors() == 0)
        uniform_limit();
}

// A function that calls itself, directly or through others, is an error
// whether or not anything calls it; so is one called and never defined.
void Checker::recursion()
{
    enum class Mark : std::uint8_t {
        New,
        Open,
        Done,
    };
    std::vector<Mark> marks(m_shader.function_store.size(), Mark::New);
    struct Frame {
        Function const* function;
        std::size_t next;
    };
    for (Function const* start : m_shader.functions) {
        if (marks[static_cast<std::size_t>(start->index)] != Mark::New)
            continue;
        std::vector<Frame> stack { { start, 0 } };
        marks[static_cast<std::size_t>(start->index)] = Mark::Open;
        while (!stack.empty()) {
            Frame& frame = stack.back();
            if (frame.next == frame.function->calls.size()) {
                marks[static_cast<std::size_t>(frame.function->index)] = Mark::Done;
                stack.pop_back();
                continue;
            }
            Function const* callee = frame.function->calls[frame.next++];
            if (!callee->body) {
                m_log.error(frame.function->line, "'" + callee->name + "' is called and never defined");
                return;
            }
            Mark& mark = marks[static_cast<std::size_t>(callee->index)];
            if (mark == Mark::Open) {
                m_log.error(callee->line, "'" + callee->name + "' calls itself, directly or through other functions");
                return;
            }
            if (mark == Mark::New) {
                mark = Mark::Open;
                stack.push_back({ callee, 0 });
            }
        }
    }
}

void Checker::reach()
{
    if (!m_shader.main)
        return;
    std::vector<Function*> pending { m_shader.main };
    m_shader.main->reached = true;
    while (!pending.empty()) {
        Function* function = pending.back();
        pending.pop_back();
        for (Function* callee : function->calls) {
            if (!callee->reached) {
                callee->reached = true;
                pending.push_back(callee);
            }
        }
    }
}

bool Checker::constant_index(Expr const* expr) const
{
    if (expr->value)
        return true;
    if (expr->kind == ExprKind::Variable)
        return is_loop_index(expr->variable) || expr->variable->storage == Storage::Constant;
    return std::all_of(expr->args.begin(), expr->args.end(), [&](Expr const* arg) { return constant_index(arg); });
}

void Checker::limit_expression(Expr const* expr)
{
    if (!expr)
        return;
    bool const steps = expr->kind == ExprKind::Unary
        && (expr->op == Operator::PreIncrement || expr->op == Operator::PreDecrement || expr->op == Operator::PostIncrement || expr->op == Operator::PostDecrement);
    if ((expr->kind == ExprKind::Assign || steps) && is_loop_index(root_variable(expr->args[0])))
        m_log.error(expr->line, "a loop's index is not changed in the loop's body");
    if (expr->kind == ExprKind::Call) {
        for (std::size_t i = 0; i < expr->args.size(); ++i) {
            if (expr->function->parameters[i]->direction != Direction::In && is_loop_index(root_variable(expr->args[i])))
                m_log.error(expr->line, "a loop's index is not passed where a function may change it");
        }
    }
    if (expr->kind == ExprKind::Index) {
        Variable const* root = root_variable(expr->args[0]);
        bool const free = m_shader.m_stage == Stage::Vertex && root && root->storage == Storage::Uniform && !contains_sampler(expr->args[0]->type);
        if (!free && !constant_index(expr->args[1]))
            m_log.error(expr->line, "an index is a constant expression or made of loop indices");
    }
    for (Expr const* arg : expr->args)
        limit_expression(arg);
}

void Checker::limit_for(Stmt const* statement)
{
    int const line = statement->line;
    // for (type index = constant; index op constant; index up or down by a constant)
    Stmt const* init = statement->init;
    if (init && init->kind == StmtKind::Sequence && init->children.size() == 1)
        init = init->children[0];
    Variable const* index = nullptr;
    if (init && init->kind == StmtKind::Declaration && init->expr && init->expr->value && init->variable->type.is_scalar()
        && (init->variable->type.base == Base::Int || init->variable->type.base == Base::Float))
        index = init->variable;
    if (!index) {
        m_log.error(line, "a for loop begins by declaring its index, an int or a float set to a constant");
        return;
    }
    Expr const* condition = statement->expr;
    bool good = condition && !statement->condition_declaration && condition->kind == ExprKind::Binary;
    if (good) {
        Operator const op = condition->op;
        good = (op == Operator::Less || op == Operator::Greater || op == Operator::LessEqual || op == Operator::GreaterEqual || op == Operator::Equal || op == Operator::NotEqual)
            && condition->args[0]->kind == ExprKind::Variable && condition->args[0]->variable == index && condition->args[1]->value;
    }
    if (!good) {
        m_log.error(line, "a for loop's condition compares its index with a constant");
        return;
    }
    Expr const* step = statement->step;
    good = step != nullptr;
    if (good && step->kind == ExprKind::Unary) {
        good = (step->op == Operator::PreIncrement || step->op == Operator::PreDecrement || step->op == Operator::PostIncrement || step->op == Operator::PostDecrement)
            && step->args[0]->kind == ExprKind::Variable && step->args[0]->variable == index;
    } else if (good && step->kind == ExprKind::Assign) {
        good = (step->op == Operator::Add || step->op == Operator::Subtract) && step->args[0]->kind == ExprKind::Variable
            && step->args[0]->variable == index && step->args[1]->value;
    } else {
        good = false;
    }
    if (!good) {
        m_log.error(line, "a for loop's last clause moves its index up or down by a constant");
        return;
    }
    m_loop_indices.push_back(index);
    limit_statement(statement->body);
    m_loop_indices.pop_back();
}

void Checker::limit_statement(Stmt const* statement)
{
    if (!statement || m_log.full())
        return;
    switch (statement->kind) {
    case StmtKind::Block:
    case StmtKind::Sequence:
    case StmtKind::Switch:
        for (Stmt const* child : statement->children)
            limit_statement(child);
        break;
    case StmtKind::Expression:
    case StmtKind::Return:
    case StmtKind::Declaration:
        limit_expression(statement->expr);
        break;
    case StmtKind::If:
        // An else-if chain is walked along, not down.
        for (Stmt const* link = statement; link; link = link->otherwise) {
            if (link->kind != StmtKind::If) {
                limit_statement(link);
                break;
            }
            limit_expression(link->expr);
            limit_statement(link->body);
        }
        break;
    case StmtKind::While:
    case StmtKind::DoWhile:
        m_log.error(statement->line, statement->kind == StmtKind::While ? "a while loop is more than WebGL's GLSL ES 1.00 takes: only for loops" : "a do loop is more than WebGL's GLSL ES 1.00 takes: only for loops");
        break;
    case StmtKind::For:
        limit_for(statement);
        break;
    default:
        break;
    }
}

void Checker::use_expression(Expr const* expr)
{
    if (!expr)
        return;
    if (expr->kind == ExprKind::Variable)
        expr->variable->used = true;
    for (Expr const* arg : expr->args)
        use_expression(arg);
}

void Checker::use_statement(Stmt const* statement)
{
    if (!statement)
        return;
    if (statement->kind == StmtKind::If) {
        for (Stmt const* link = statement; link; link = link->otherwise) {
            if (link->kind != StmtKind::If) {
                use_statement(link);
                break;
            }
            use_expression(link->expr);
            use_statement(link->body);
        }
        return;
    }
    use_expression(statement->expr);
    use_expression(statement->step);
    use_statement(statement->init);
    use_statement(statement->condition_declaration);
    use_statement(statement->body);
    for (Stmt const* child : statement->children)
        use_statement(child);
}

// The uniforms the stage uses, against how many vectors the context has
// for them.
void Checker::uniform_limit()
{
    std::vector<Leaf> leaves;
    for (Variable const* variable : m_shader.globals) {
        if (variable->storage != Storage::Uniform || variable->block || !variable->used)
            continue;
        int samplers = 0;
        leaves_of(variable->name, variable->type, false, 0, samplers, leaves);
        if (leaves.size() > most_leaves) {
            m_log.error(variable->line, "the shader uses more uniforms than the context has room for");
            return;
        }
    }
    std::erase_if(leaves, [](Leaf const& leaf) { return leaf.type.base == Base::Sampler; });
    Limits const& limits = m_shader.options.limits;
    int const vectors = m_shader.m_stage == Stage::Vertex ? limits.max_vertex_uniform_vectors : limits.max_fragment_uniform_vectors;
    if (!fits_in_vectors(leaves, vectors))
        m_log.error(0, "the shader uses more uniforms than the context has room for");
}

}

void check(ShaderData& shader, Log& log)
{
    Checker checker(shader, log);
    checker.run();
}

}
