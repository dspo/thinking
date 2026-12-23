#include "kernel/recipe/recipe.h"

#include "kernel/commit/ops.h"

namespace thinking::kernel {

std::expected<void, Error> validateRecipeOp(const RecipeOp &op) {
    auto parsed = parseOp(opToJson(Op{op}));
    if (!parsed) return std::unexpected(parsed.error());
    if (!std::holds_alternative<RecipeOp>(*parsed)) {
        return std::unexpected(Error{"invalid_op", "recipe did not re-parse"});
    }
    return {};
}

}  // namespace thinking::kernel
