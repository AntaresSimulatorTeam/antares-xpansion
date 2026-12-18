#pragma once

// EXPERIMENT : integer in-out stabilization
//
// Projection problem used by the integer in-out stabilization. Given the best point so far
// x_in and the master solution x_out, it finds an integer point x on the "discrete segment"
// between them : candidates on which x_in and x_out agree keep their value, and exactly
// k = round(alpha * sum_i |x_out_i - x_in_i|) steps are taken from x_in towards x_out (for
// binaries : exactly k of the |D| differences are flipped). Among these points, the one chosen
// minimizes the master objective (investment costs + thetas, current cuts included).
//
// The problem is a clone of the master (built once, kept in sync with the master cuts):
//   min   master objective
//   s.t.  min(x_in_i, x_out_i) <= x_i <= max(x_in_i, x_out_i)     (bounds updated each iteration)
//         sum_i s_i * (x_i - x_in_i) = k,  s_i = sign(x_out_i - x_in_i)   (segment row)
//         master constraints + cuts (thetas upper bound freed), x integer
// As x_i lies between x_in_i and x_out_i, s_i * (x_i - x_in_i) = |x_i - x_in_i| : the segment row
// is linear. For binaries it reads sum_{x_in=0} x_i + sum_{x_in=1} (1 - x_i) = k.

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
     * @param master : used to copy the cuts added since the last call
     * @return false if the projection problem could not be solved to optimality
     * (x_cut and master_only_vars_cut are then left untouched)
     */
    bool Project(const WorkerMaster& master,
                 const Point& x_in,
                 const Point& x_out,
                 double alpha,
                 Point& x_cut,
                 DblVector& master_only_vars_cut);

    // Values used at the last call to Project, for logging
    [[nodiscard]] long long LastStepCount() const
    {
        return last_k_;
    }

    [[nodiscard]] double LastDistance() const
    {
        return last_distance_;
    }

private:
    // Copies the master rows (cuts) added since the last call. Master rows are only appended.
    void SyncCuts(const WorkerMaster& master);

    std::shared_ptr<SolverAbstract> solver_;
    std::vector<std::pair<std::string, int>> candidates_; // name, column id
    std::vector<double> segment_coefs_;                   // current coefficients of segment row
    std::vector<int> master_only_cols_;
    std::vector<bool> master_only_is_integer_;
    int segment_row_ = -1;
    int master_rows_synced_ = 0;
    long long last_k_ = 0;
    double last_distance_ = 0;
};
