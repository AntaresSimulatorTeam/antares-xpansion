#pragma once

// EXPERIMENT : integer in-out stabilization
//
// Projection problem used by the integer in-out stabilization. Given the master
// solution x_out and a target X for the sum of the candidates (structure.txt
// variables), it finds an integer point x, feasible for the master constraints,
// such that sum(x) = X and minimizing the Hamming (L1) distance to x_out.
//
// The problem is a clone of the master (built once, objective replaced):
//   min   sum_i (d+_i + d-_i)                           (candidates i)
//       + eps * sum_j (d+_j + d-_j)                     (master-only variables j)
//   s.t.  x_i - d+_i + d-_i = x_out_i                   (rhs updated each iteration)
//         x_j - d+_j + d-_j = master_only_out_j         (rhs updated each iteration)
//         sum_i x_i = X                                  (rhs updated each iteration)
//         original master constraints (cuts never restrict x as thetas are freed)

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "antares-xpansion/multisolver_interface/SolverAbstract.h"
#include "common.h"

class WorkerMaster;

class IntegerInOutProjector // EXPERIMENT
{
public:
    explicit IntegerInOutProjector(const WorkerMaster& master);

    /**
     * @brief Computes the integer separation point.
     * @return false if the projection problem could not be solved to optimality
     * (x_cut and master_only_vars_cut are then left untouched)
     */
    bool Project(const Point& x_out,
                 const DblVector& master_only_vars_out,
                 long long target_sum,
                 Point& x_cut,
                 DblVector& master_only_vars_cut);

private:
    // Weight of the distance of master-only variables in the objective : only used to avoid
    // arbitrary values for these variables, candidates distance must prevail
    static constexpr double MASTER_ONLY_DISTANCE_WEIGHT = 1e-3;

    std::shared_ptr<SolverAbstract> solver_;
    std::vector<std::pair<std::string, int>> candidates_; // name, column id
    std::vector<int> candidates_distance_rows_;
    std::vector<int> master_only_cols_;
    std::vector<int> master_only_distance_rows_;
    std::vector<bool> master_only_is_integer_;
    int cardinality_row_ = -1;
};
