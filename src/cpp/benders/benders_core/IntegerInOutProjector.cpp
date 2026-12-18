// EXPERIMENT : integer in-out stabilization (see IntegerInOutProjector.h)

#include "antares-xpansion/benders/benders_core/IntegerInOutProjector.h"

#include <algorithm>
#include <cmath>
#include <unordered_set>

#include "antares-xpansion/benders/benders_core/WorkerMaster.h"
#include "antares-xpansion/helpers/solver_utils.h"

namespace
{
constexpr double INFINITE_BOUND = 1e20;
}

IntegerInOutProjector::IntegerInOutProjector(const WorkerMaster& master) // EXPERIMENT
{
    // The clone keeps the master objective (investment costs + thetas) and the cuts already
    // present in the master
    solver_ = std::shared_ptr<SolverAbstract>(master._solver->clone());
    solver_->set_output_log_level(0);
    master_rows_synced_ = master._solver->get_nrows();

    // Free the thetas upper bound (may be fixed by BOUND_ALPHA in the master) : the projection
    // problem must stay feasible whatever the restriction on the candidates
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

    // Segment row : sum_i s_i x_i = k + sum_i s_i x_in_i, coefficients and rhs set in Project
    const int n_cand = static_cast<int>(candidates_.size());
    std::vector<int> mclind;
    mclind.reserve(n_cand);
    for (const auto& [name, id]: candidates_)
    {
        mclind.push_back(id);
    }
    segment_coefs_.assign(n_cand, 1.0);
    segment_row_ = solver_->get_nrows();
    solver_addrows(*solver_, {'E'}, {0.0}, {}, {0, n_cand}, mclind, segment_coefs_);
}

void IntegerInOutProjector::SyncCuts(const WorkerMaster& master) // EXPERIMENT
{
    const SolverAbstract& master_solver = *master._solver;
    const int master_nrows = master_solver.get_nrows();
    if (master_nrows <= master_rows_synced_)
    {
        return;
    }
    const int first = master_rows_synced_;
    const int last = master_nrows - 1;
    const int n_new_rows = master_nrows - master_rows_synced_;

    const int capacity = master_solver.get_nelems();
    std::vector<int> mstart(n_new_rows + 1);
    std::vector<int> mclind(capacity);
    std::vector<double> matval(capacity);
    int nels = 0;
    master_solver.get_rows(mstart.data(), mclind.data(), matval.data(), capacity, &nels, first, last);
    mclind.resize(nels);
    matval.resize(nels);

    std::vector<char> row_types(n_new_rows);
    std::vector<double> rhs(n_new_rows);
    solver_getrowtype(master_solver, row_types, first, last);
    solver_getrhs(master_solver, rhs, first, last);

    // Rows are appended after the segment row : its index does not change. Column indices are the
    // same in the master and in the clone (no column added to the clone).
    solver_addrows(*solver_, row_types, rhs, {}, mstart, mclind, matval);
    master_rows_synced_ = master_nrows;
}

bool IntegerInOutProjector::Project(const WorkerMaster& master,
                                    const Point& x_in,
                                    const Point& x_out,
                                    double alpha,
                                    Point& x_cut,
                                    DblVector& master_only_vars_cut) // EXPERIMENT
{
    SyncCuts(master);

    std::vector<int> bound_ids;
    std::vector<char> bound_types;
    std::vector<double> bound_values;
    double total_distance = 0;
    double segment_rhs = 0;
    for (size_t i = 0; i < candidates_.size(); ++i)
    {
        const auto& [name, id] = candidates_[i];
        const double in = x_in.at(name);
        const double out = x_out.at(name);

        // Box between x_in and x_out : fixes the candidates on which both points agree
        bound_ids.insert(bound_ids.end(), {id, id});
        bound_types.insert(bound_types.end(), {'L', 'U'});
        bound_values.insert(bound_values.end(), {std::min(in, out), std::max(in, out)});

        const double s = (out > in) ? 1.0 : ((out < in) ? -1.0 : 0.0);
        if (s != segment_coefs_[i])
        {
            solver_->chg_coef(segment_row_, id, s);
            segment_coefs_[i] = s;
        }
        segment_rhs += s * in;
        total_distance += std::abs(out - in);
    }
    last_distance_ = total_distance;
    last_k_ = std::llround(alpha * total_distance);

    solver_->chg_bounds(bound_ids, bound_types, bound_values);
    solver_->chg_rhs(segment_row_, static_cast<double>(last_k_) + segment_rhs);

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
