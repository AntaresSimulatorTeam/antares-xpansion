// EXPERIMENT : integer in-out stabilization (see IntegerInOutProjector.h)

#include "antares-xpansion/benders/benders_core/IntegerInOutProjector.h"

#include <cmath>
#include <numeric>
#include <unordered_set>

#include "antares-xpansion/benders/benders_core/WorkerMaster.h"
#include "antares-xpansion/helpers/solver_utils.h"

namespace
{
constexpr double INFINITE_BOUND = 1e20;
}

IntegerInOutProjector::IntegerInOutProjector(const WorkerMaster& master) // EXPERIMENT
{
    solver_ = std::shared_ptr<SolverAbstract>(master._solver->clone());
    solver_->set_output_log_level(0);
    {
        // Do not use set_obj_to_zero : SolverXpress::set_obj_to_zero has an off-by-one error
        // (calls set_obj(.., 0, ncols) instead of ncols - 1) and SolverClp sets the row objective
        const int ncols = solver_->get_ncols();
        std::vector<int> all_cols(ncols);
        std::iota(all_cols.begin(), all_cols.end(), 0);
        solver_->chg_obj(all_cols, std::vector<double>(ncols, 0.0));
    }

    // Cuts only involve the subproblem cost variables (thetas). Freeing their upper bound
    // (which may be fixed by BOUND_ALPHA) ensures that cuts never restrict the candidates.
    const auto theta_ids = master.GetSubproblemCostsVarIds();
    if (!theta_ids.empty())
    {
        solver_->chg_bounds(theta_ids,
                            std::vector<char>(theta_ids.size(), 'U'),
                            std::vector<double>(theta_ids.size(), INFINITE_BOUND));
    }

    // The master may currently be relaxed (initial relaxation, outer loop...) : restore the
    // integrity of the integer variables in the projection problem
    const auto int_ids = master.get_id_int_vars();
    if (!int_ids.empty())
    {
        solver_->chg_col_type(int_ids, std::vector<char>(int_ids.size(), 'I'));
    }
    const std::unordered_set<int> int_ids_set(int_ids.begin(), int_ids.end());

    for (const auto& [name, id]: master._name_to_id)
    {
        candidates_.emplace_back(name, id);
    }
    master_only_cols_ = master._id_master_only_vars;
    for (const int id: master_only_cols_)
    {
        master_only_is_integer_.push_back(int_ids_set.contains(id));
    }

    // Distance columns : 2 per tracked variable (d+, d-), candidates first, then master-only vars
    const int n_cand = static_cast<int>(candidates_.size());
    const int n_mo = static_cast<int>(master_only_cols_.size());
    const int n_tracked = n_cand + n_mo;
    const int first_dist_col = solver_->get_ncols();

    std::vector<double> obj(2 * n_tracked, 1.0);
    for (int k = 2 * n_cand; k < 2 * n_tracked; ++k)
    {
        obj[k] = MASTER_ONLY_DISTANCE_WEIGHT;
    }
    solver_addcols(*solver_,
                   obj,
                   std::vector<int>(2 * n_tracked, 0),
                   {},
                   {},
                   std::vector<double>(2 * n_tracked, 0.0),
                   std::vector<double>(2 * n_tracked, INFINITE_BOUND),
                   std::vector<char>(2 * n_tracked, 'C'),
                   {});

    // Rows : x_k - d+_k + d-_k = target_k (rhs set at each projection), then sum(x_cand) = X
    std::vector<char> row_types(n_tracked + 1, 'E');
    std::vector<double> rhs(n_tracked + 1, 0.0);
    std::vector<int> mstart;
    std::vector<int> mclind;
    std::vector<double> matval;
    mstart.reserve(n_tracked + 2);

    auto add_distance_row = [&](int var_col, int k)
    {
        mstart.push_back(static_cast<int>(mclind.size()));
        mclind.insert(mclind.end(), {var_col, first_dist_col + 2 * k, first_dist_col + 2 * k + 1});
        matval.insert(matval.end(), {1.0, -1.0, 1.0});
    };
    for (int k = 0; k < n_cand; ++k)
    {
        add_distance_row(candidates_[k].second, k);
    }
    for (int j = 0; j < n_mo; ++j)
    {
        add_distance_row(master_only_cols_[j], n_cand + j);
    }
    mstart.push_back(static_cast<int>(mclind.size()));
    for (const auto& [name, id]: candidates_)
    {
        mclind.push_back(id);
        matval.push_back(1.0);
    }
    mstart.push_back(static_cast<int>(mclind.size()));

    const int first_row = solver_->get_nrows();
    solver_addrows(*solver_, row_types, rhs, {}, mstart, mclind, matval);

    for (int k = 0; k < n_cand; ++k)
    {
        candidates_distance_rows_.push_back(first_row + k);
    }
    for (int j = 0; j < n_mo; ++j)
    {
        master_only_distance_rows_.push_back(first_row + n_cand + j);
    }
    cardinality_row_ = first_row + n_tracked;
}

bool IntegerInOutProjector::Project(const Point& x_out,
                                    const DblVector& master_only_vars_out,
                                    long long target_sum,
                                    Point& x_cut,
                                    DblVector& master_only_vars_cut) // EXPERIMENT
{
    for (size_t k = 0; k < candidates_.size(); ++k)
    {
        solver_->chg_rhs(candidates_distance_rows_[k], x_out.at(candidates_[k].first));
    }
    for (size_t j = 0; j < master_only_cols_.size(); ++j)
    {
        solver_->chg_rhs(master_only_distance_rows_[j], master_only_vars_out[j]);
    }
    solver_->chg_rhs(cardinality_row_, static_cast<double>(target_sum));

    if (solver_->solve_mip() != SOLVER_STATUS::OPTIMAL)
    {
        return false;
    }

    std::vector<double> solution(solver_->get_ncols());
    solver_->get_mip_sol(solution.data());

    for (const auto& [name, id]: candidates_)
    {
        x_cut[name] = std::round(solution[id]);
    }
    master_only_vars_cut.resize(master_only_cols_.size());
    for (size_t j = 0; j < master_only_cols_.size(); ++j)
    {
        const double value = solution[master_only_cols_[j]];
        master_only_vars_cut[j] = master_only_is_integer_[j] ? std::round(value) : value;
    }
    return true;
}
