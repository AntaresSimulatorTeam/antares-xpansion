#include "antares-xpansion/benders/benders_core/BendersBase.h"

#include <chrono>
#include <cmath> // EXPERIMENT
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <numeric>
#include <utility>

#include "antares-xpansion/benders/benders_core/BendersProblemFromFile.h"
#include "antares-xpansion/benders/benders_core/LastIterationPrinter.h"
#include "antares-xpansion/benders/benders_core/LastIterationReader.h"
#include "antares-xpansion/benders/benders_core/LastIterationWriter.h"
#include "antares-xpansion/helpers/solver_utils.h"
#include "antares-xpansion/xpansion_interfaces/LogUtils.h"

// EXPERIMENT : integer candidates values rounded, to compare points exactly
static Point RoundedPoint(const Point& point)
{
    Point rounded;
    for (const auto& [name, value]: point)
    {
        rounded.emplace(name, std::round(value));
    }
    return rounded;
}

BendersBase::BendersBase(BendersBaseOptions options,
                         Logger logger,
                         std::shared_ptr<Output::OutputWriter> writer,
                         std::shared_ptr<MathLoggerDriver> mathLoggerDriver,
                         std::shared_ptr<ICommunicationStrategy> communication_strategy):
    _logger(std::move(logger)),
    _writer(std::move(writer)),
    mathLoggerDriver_(std::move(mathLoggerDriver)),
    _options(std::move(options)),
    _csv_file_path(std::filesystem::path(_options.OUTPUTROOT) / (_options.CSV_NAME + ".csv")),
    communication_strategy_(std::move(communication_strategy))
{
}

bool BendersBase::shouldParallelize() const
{
    if (communication_strategy_)
    {
        return communication_strategy_->ShouldParallelize();
    }
    // Default when no strategy is provided (e.g., in test doubles):
    // use local TBB parallelism
    return true;
}

/*!
 *  \brief Initialize set of data used in the loop
 */
void BendersBase::init_data()
{
    _data.lb = relevantIterationData_.last._lb = -1e20;
    _data.ub = relevantIterationData_.last._ub = +1e20;
    _data.best_ub = relevantIterationData_.last._best_ub = +1e20;
    _data.stop = false;
    _data.it = 0;
    _data.overall_subpb_cost_under_approx = 0;
    _data.invest_cost = relevantIterationData_.last._invest_cost = 0;
    _data.best_it = 0;
    _data.stopping_criterion = StoppingCriterion::empty;
    _data.is_in_initial_relaxation = false;
    _data.cumulative_number_of_subproblem_solved = 0;
    relevantIterationData_.best = relevantIterationData_.last;
    _data.benders_time = 0;
    _data.iteration_time = 0;
    _data.timer_master = 0;
    _data.subproblems_walltime = 0;
    criteria_vector_for_each_iteration_.clear();
}

void BendersBase::OpenCsvFile()
{
    if (!_csv_file.is_open())
    {
        const auto opening_mode = _options.RESUME ? std::ios::app : std::ios::trunc;
        _csv_file.open(_csv_file_path, std::ios::out | opening_mode);
        if (_csv_file && !_options.RESUME)
        {
            _csv_file << "Ite;Worker;Problem;Id;UB;LB;bestUB;simplexiter;jump;single_"
                         "subpb_costs_under_approx;"
                         "time;basis;"
                      << std::endl;
        }
        else
        {
            using namespace std::string_literals;
            _logger->display_message("Impossible to open the .csv file: "s
                                     + _csv_file_path.string());
        }
    }
}

void BendersBase::CloseCsvFile()
{
    if (_csv_file.is_open())
    {
        _csv_file.close();
    }
}

void BendersBase::PrintCurrentIterationCsv()
{
    if (relevantIterationData_.last._valid)
    {
        auto ite = _data.it - 1;
        Point x_cut;
        // Write first problem : use result of best iteration
        if (ite == 0)
        {
            int best_it_index = _data.best_it - 1;
            if (best_it_index >= 0)
            {
                x_cut = relevantIterationData_.best.get_x_cut();
            }
        }
        else
        {
            x_cut = relevantIterationData_.last.get_x_cut();
        }
        print_master_and_cut(_csv_file,
                             ite + 1 + iterations_before_resume,
                             relevantIterationData_.last,
                             x_cut);
    }
}

/*!
 *  \brief Print in a file subproblem's information
 *
 *  \param stream : output stream
 *
 *  \param handler : handler to manage subproblem data
 *
 *  \param name : problem name
 *
 *  \param subproblem_index : problem id
 */
void print_cut_csv(std::ostream& stream,
                   const PlainData::SubProblemData& subproblem_data,
                   const std::string& subproblem_name,
                   int subproblem_index,
                   double alpha_i)
{
    stream << "Subproblem" << ";";
    stream << subproblem_name << ";";
    stream << subproblem_index << ";";
    stream << subproblem_data.subproblem_cost << ";";
    stream << ";";
    stream << ";";
    stream << subproblem_data.simplex_iter << ";";
    stream << ";";
    stream << alpha_i << ";";
    stream << subproblem_data.subproblem_timer << ";";
    stream << ";";
    stream << std::endl;
}

void BendersBase::print_master_and_cut(std::ostream& file,
                                       int ite,
                                       WorkerMasterData& trace,
                                       const Point& x_cut)
{
    file << ite << ";";

    print_master_csv(file, trace, x_cut);

    for (auto& [subproblem_name, subproblem_data]: trace._cut_trace)
    {
        auto problem_id = _problem_to_id[subproblem_name];
        file << ite << ";";
        print_cut_csv(file,
                      subproblem_data,
                      subproblem_name,
                      problem_id,
                      _data.single_subpb_costs_under_approx[problem_id]);
    }
}

/*!
 *  \brief Print in a file master's information
 *
 *  \param stream : output stream
 *
 *  \param trace : storage of problem data
 *
 *  \param x_cut : cut point determined after the master resolution
 */
void BendersBase::print_master_csv(std::ostream& stream,
                                   const WorkerMasterData& trace,
                                   const Point& x_cut) const
{
    stream << "Master" << ";";
    stream << _options.MASTER_NAME << ";";
    stream << _data.nsubproblem << ";";
    stream << trace._ub << ";";
    stream << trace._lb << ";";
    stream << trace._best_ub << ";";
    stream << ";";
    stream << norm_point(x_cut, trace.get_x_cut()) << ";";
    stream << ";";
    stream << trace._master_duration << ";";
    stream << std::endl;
}

/*!
 *  \brief Update best upper bound and best optimal variables
 *
 *	Function to update best upper bound and best optimal variables regarding
 *the current ones
 */
void BendersBase::update_best_ub()
{
    if (_data.ub < _data.best_ub)
    {
        _data.x_in = _data.x_cut;
        _data.master_only_vars_in = _data.master_only_vars_cut;
        _data.best_ub = _data.ub;
        _data.best_it = _data.it;
        FillWorkerMasterData(relevantIterationData_.best);
        _data.criteria_current_iteration_data.max_criterion_best_it
          = _data.criteria_current_iteration_data.max_criterion;
        _data.criteria_current_iteration_data.max_criterion_area_best_it
          = _data.criteria_current_iteration_data.max_criterion_area;
        relevantIterationData_.best._cut_trace = relevantIterationData_.last._cut_trace;
        best_iteration_data = bendersDataToLogData(_data);
    }
}

/*!
 *  \brief Check if initial relaxation should stop
 */
bool BendersBase::ShouldRelaxationStop() const
{
    return (_data.stopping_criterion != StoppingCriterion::empty)
           || (((_data.best_ub - _data.lb) / _data.best_ub) <= _options.RELAXED_GAP);
}

/*!
 *  \brief Update stopping criterion
 *
 *  Method updating the stopping criterion and reinitializing some datas
 *
 */
void BendersBase::UpdateStoppingCriterion()
{
    if (_data.benders_time > _options.TIME_LIMIT)
    {
        _data.stopping_criterion = StoppingCriterion::timelimit;
    }
    else if ((_options.MAX_ITERATIONS != -1) && (_data.it >= _options.MAX_ITERATIONS))
    {
        _data.stopping_criterion = StoppingCriterion::max_iteration;
    }
    else if (_data.lb + _options.ABSOLUTE_GAP >= _data.best_ub)
    {
        _data.stopping_criterion = StoppingCriterion::absolute_gap;
    }
    // keep parentheses around (std::max) to prevent build failure on windows
    else if (((_data.best_ub - _data.lb) / (std::max)(std::abs(_data.best_ub), std::abs(_data.lb)))
             <= _options.RELATIVE_GAP)
    {
        _data.stopping_criterion = StoppingCriterion::relative_gap;
    }
}

bool BendersBase::ShouldBendersStop()
{
    UpdateStoppingCriterion();
    // EXPERIMENT : integer in-out, the lower bound comes from x_out. If the gap is reached but
    // x_out has never been evaluated, do one more iteration evaluating x_out before stopping.
    // At most one extra iteration : lb only increases and best_ub only decreases, so the gap
    // stays reached and x_out of the extra iteration will be visited.
    if (integer_in_out_ && _data.it >= 1
        && (_data.stopping_criterion == StoppingCriterion::absolute_gap
            || _data.stopping_criterion == StoppingCriterion::relative_gap)
        && !visited_integer_points_.contains(RoundedPoint(_data.x_out)))
    {
        _logger->display_message(
          "\tInteger in-out : gap reached, one more iteration to evaluate master solution");
        _data.stopping_criterion = StoppingCriterion::empty;
        force_x_out_next_iteration_ = true;
        return false;
    }
    return (_data.stopping_criterion != StoppingCriterion::empty)
           && !_data.is_in_initial_relaxation;
}

void BendersBase::FillWorkerMasterData(WorkerMasterData& data) const
{
    data._lb = _data.lb;
    data._ub = _data.ub;
    data._best_ub = _data.best_ub;
    data._x_in = std::make_shared<Point>(_data.x_in);
    data._x_out = std::make_shared<Point>(_data.x_out);
    data._x_cut = std::make_shared<Point>(_data.x_cut);
    data._max_invest = std::make_shared<Point>(_data.max_invest);
    data._min_invest = std::make_shared<Point>(_data.min_invest);
    data._master_duration = _data.timer_master;
    data._subproblem_duration = _data.subproblems_walltime;
    data._invest_cost = _data.invest_cost;
    data._operational_cost = _data.subproblem_cost;
    data._valid = true;
}

/*!
 *  \brief Update trace of the Benders for the current iteration
 *
 *  Fonction to store the current Benders data in the trace
 */
void BendersBase::UpdateTrace()
{
    FillWorkerMasterData(relevantIterationData_.last);
    // TODO Outer loop --> de-comment for general case
    // workerMasterDataVect_.push_back(relevantIterationData_.last);
}

bool BendersBase::is_initial_relaxation_requested() const
{
    return (_options.MASTER_FORMULATION == MasterFormulation::INTEGER
            && _options.SEPARATION_PARAM < 1 && !integer_in_out_); // EXPERIMENT : && !integer_in_out_
}

bool BendersBase::SwitchToIntegerMaster(bool is_relaxed) const
{
    return is_initial_relaxation_requested() && is_relaxed && ShouldRelaxationStop();
}

void BendersBase::SetDataPreRelaxation()
{
    _data.is_in_initial_relaxation = true;
}

void BendersBase::ResetDataPostRelaxation()
{
    _data.is_in_initial_relaxation = false;
    _data.best_ub = 1e+20;
    _data.best_it = 0;
    _data.stopping_criterion = StoppingCriterion::empty;
    _options.SEPARATION_PARAM = 1;
}

void BendersBase::HandleInitialMasterRelaxation()
{
    InitStabilizationMode(); // EXPERIMENT : must be called before is_initial_relaxation_requested
    if (_options.MASTER_FORMULATION == MasterFormulation::RELAXED)
    {
        DeactivateIntegrityConstraints();
    }
    else if (is_initial_relaxation_requested())
    {
        // Case of integer master with separation parameter < 1, needs to register that we are in
        // initial relaxation state to be able to fallback to integer master at the end of the
        // algorithm
        _logger->LogAtInitialRelaxation();
        DeactivateIntegrityConstraints();
        SetDataPreRelaxation();
    }
}

/*!
 *  \brief Check if every subproblem has been solved to optimality
 *
 *  \param all_package : storage of each subproblems status
 *  \param data : BendersData used to get master solving status
 */
void BendersBase::check_status(const SubProblemDataMap& subproblem_data_map) const
{
    if (_data.master_status != SOLVER_STATUS::OPTIMAL)
    {
        std::ostringstream msg;
        auto log_location = LOGLOCATION;
        msg << "Master status is " + std::to_string(_data.master_status) << std::endl;
        _logger->display_message(log_location + msg.str());
        throw InvalidSolverStatusException(msg.str(), log_location);
    }
    for (const auto& [subproblem_name, subproblemData]: subproblem_data_map)
    {
        if (subproblemData.lpstatus != SOLVER_STATUS::OPTIMAL)
        {
            std::ostringstream stream;
            auto log_location = LOGLOCATION;
            stream << "Subproblem " << subproblem_name << " status is " << subproblemData.lpstatus
                   << std::endl;
            _logger->display_message(log_location + stream.str());
            throw InvalidSolverStatusException(stream.str(), log_location);
        }
    }
}

/*!
 *  \brief Solve and get optimal variables of the Master Problem
 *
 *  Method to solve and get optimal variables of the Master Problem and update
 * upper and lower bound
 *
 */
void BendersBase::get_master_value()
{
    Timer timer_master;

    _data.single_subpb_costs_under_approx.resize(_data.nsubproblem);
    _data.master_only_vars_out.resize(_master->_id_master_only_vars.size());
    if (_options.BOUND_ALPHA)
    {
        _master->fix_alpha(_data.best_ub);
    }
    _master->solve(_data.master_status,
                   _options.OUTPUTROOT,
                   _options.LAST_MASTER_MPS + MPS_SUFFIX,
                   _writer);

    _master->get(_data.x_out,
                 _data.overall_subpb_cost_under_approx,
                 _data.single_subpb_costs_under_approx,
                 _data.master_only_vars_out); /*Get the optimal variables of the
                                                            Master Problem*/
    _master->get_value(_data.lb);             /*Get the optimal value of the Master Problem*/

    for (const auto& pairIdName: _master->_id_to_name)
    {
        _master->_solver->get_ub(&_data.max_invest[pairIdName.second],
                                 pairIdName.first,
                                 pairIdName.first);
        _master->_solver->get_lb(&_data.min_invest[pairIdName.second],
                                 pairIdName.first,
                                 pairIdName.first);
    }

    _data.timer_master = timer_master.elapsed();
}

void BendersBase::DeactivateIntegrityConstraints() const
{
    _master->DeactivateIntegrityConstraints();
}

void BendersBase::ActivateIntegrityConstraints() const
{
    _master->ActivateIntegrityConstraints();
}

void BendersBase::ComputeXCut()
{
    // EXPERIMENT
    if (integer_in_out_)
    {
        ComputeIntegerXCut();
        return;
    }
    if (_data.it == 1)
    {
        _data.x_in = _data.x_out;
        _data.x_cut = _data.x_out;
        _data.master_only_vars_in = _data.master_only_vars_out;
        _data.master_only_vars_cut = _data.master_only_vars_out;
    }
    else
    {
        for (const auto& [name, value]: _data.x_out)
        {
            _data.x_cut[name] = _options.SEPARATION_PARAM * _data.x_out[name]
                                + (1 - _options.SEPARATION_PARAM) * _data.x_in[name];
        }
        for (int i(0); i < _data.master_only_vars_out.size(); ++i)
        {
            _data.master_only_vars_cut[i] = Options().SEPARATION_PARAM
                                              * _data.master_only_vars_out[i]
                                            + (1 - Options().SEPARATION_PARAM)
                                                * _data.master_only_vars_in[i];
        }
    }
    roundXCut();
}

/*!
 *  \brief EXPERIMENT : choose between relaxed and integer in-out stabilization
 *
 *  Integer in-out is used when the master is integer, SEPARATION_PARAM < 1 and every candidate
 *  (structure.txt variable) is integer. In that case, the master is never relaxed.
 */
void BendersBase::InitStabilizationMode()
{
    integer_in_out_ = false;
    integer_projector_.reset();
    visited_integer_points_.clear();
    force_x_out_next_iteration_ = false;
    if (!_master || !IsIntegerInOutSupported()
        || _options.MASTER_FORMULATION != MasterFormulation::INTEGER
        || _options.SEPARATION_PARAM >= 1 || !_master->AreAllCandidatesInteger())
    {
        return;
    }
    integer_projector_ = std::make_unique<IntegerInOutProjector>(*_master);
    integer_in_out_ = true;
    _logger->LogAtIntegerInOutStabilization();
}

/*!
 *  \brief EXPERIMENT : integer in-out separation point
 *
 *  x_cut is on the discrete segment between x_in and x_out : candidates on which they agree are
 *  kept, exactly k = round(alpha * |x_out - x_in|_1) steps are taken from x_in towards x_out, and
 *  among these points the one minimizing the master objective (with cuts) is chosen.
 */
void BendersBase::ComputeIntegerXCut()
{
    auto use_x_out = [this]()
    {
        _data.x_cut = _data.x_out;
        _data.master_only_vars_cut = _data.master_only_vars_out;
    };

    if (_data.it == 1)
    {
        _data.x_in = _data.x_out;
        _data.master_only_vars_in = _data.master_only_vars_out;
        use_x_out();
    }
    else if (force_x_out_next_iteration_)
    {
        // Gap reached at previous iteration : evaluate x_out before stopping
        force_x_out_next_iteration_ = false;
        use_x_out();
    }
    else
    {
        const bool projected = integer_projector_->Project(*_master,
                                                           _data.x_in,
                                                           _data.x_out,
                                                           _options.SEPARATION_PARAM,
                                                           _data.x_cut,
                                                           _data.master_only_vars_cut);
        _logger->display_message(
          "\tInteger in-out : " + std::to_string(integer_projector_->LastStepCount())
          + " step(s) out of " + std::to_string(std::llround(integer_projector_->LastDistance()))
          + " between x_in and x_out");
        if (!projected)
        {
            _logger->display_message(
              "\tInteger in-out : projection problem not solved to optimality, using master "
              "solution");
            use_x_out();
        }
        // Safeguard : evaluating subproblems again at an already visited point (x_in included)
        // brings no new cut, the master would not change and the algorithm would loop. x_out is
        // always a safe choice : either it is new, or it was already visited and then
        // lb >= best_ub, so the algorithm stops on the gap criterion.
        else if (visited_integer_points_.contains(RoundedPoint(_data.x_cut)))
        {
            _logger->display_message(
              "\tInteger in-out : projected point already visited, using master solution");
            use_x_out();
        }
    }

    visited_integer_points_.insert(RoundedPoint(_data.x_cut));
}

void BendersBase::ComputeInvestCost()
{
    _data.invest_cost = 0;

    std::vector<double> obj(MasterObjectiveFunctionCoeffs());

    for (const auto& [col_name, value]: _data.x_cut)
    {
        int col_id = _master->_name_to_id[col_name];
        _data.invest_cost += obj[col_id] * _data.x_cut[col_name];
    }
    for (int i(0); i < _data.master_only_vars_cut.size(); ++i)
    {
        int col_id = _master->_id_master_only_vars[i];
        _data.invest_cost += obj[col_id] * _data.master_only_vars_cut[i];
    }
}

void BendersBase::compute_ub()
{
    ComputeInvestCost();
    _data.ub += _data.invest_cost;
}

/*!
 *  \brief Solve and store optimal variables of all Subproblem Problems
 *
 *  Method to solve and store optimal variables of all Subproblem Problems
 * after fixing trial values
 *
 *  \param subproblem_cut_package : map storing for each subproblem its cut
 */
void BendersBase::GetSubproblemCut(SubProblemDataMap& subproblem_data_map)
{
    switch (Options().CACHE_PROBLEMS)
    {
    case CacheProblems::NO_CACHE:
        GetSubproblemCutFast(subproblem_data_map);
        break;
    case CacheProblems::PER_SUB:
        GetSubproblemCutCache(subproblem_data_map);
        break;
    case CacheProblems::COMPACT:
        GetCompactInMemCuts(subproblem_data_map);
        break;
    default:
        break;
    }
}

void BendersBase::set_rank(int rank)
{
    rank_ = rank;
}

void BendersBase::GetSubproblemCutFast(SubProblemDataMap& subproblem_data_map)
{
    // With gcc9 there was no parallelisation when iterating on the map directly
    // so with project it in a vector
    std::vector<std::pair<std::string, SubproblemWorkerPtr>> nameAndWorkers;
    nameAndWorkers.reserve(subproblem_map.size());
    for (const auto& [name, worker]: subproblem_map)
    {
        nameAndWorkers.emplace_back(name, worker);
    }

    std::mutex m;
    std::exception_ptr first_exception;
    selectPolicy(
      [this, &nameAndWorkers, &m, &subproblem_data_map, &first_exception](auto& policy)
      {
          std::for_each(policy,
                        nameAndWorkers.begin(),
                        nameAndWorkers.end(),
                        [this, &m, &subproblem_data_map, &first_exception](
                          const std::pair<std::string, SubproblemWorkerPtr>& kvp)
                        {
                            // A parallel execution policy calls std::terminate if an
                            // exception escapes this callable, so any solve failure
                            // must be caught here and rethrown after the loop instead.
                            try
                            {
                                PlainData::SubProblemData subproblem_data;
                                const auto& [name, worker] = kvp;
                                SolveSubproblem(subproblem_data, name, worker, nullptr);

                                std::lock_guard guard(m);
                                subproblem_data_map[name] = subproblem_data;
                            }
                            catch (...)
                            {
                                std::lock_guard guard(m);
                                if (!first_exception)
                                {
                                    first_exception = std::current_exception();
                                }
                            }
                        });
      },
      shouldParallelize());
    if (first_exception)
    {
        std::rethrow_exception(first_exception);
    }
}

namespace
{
template<class T>
std::vector<std::pair<std::string, T&>> mapAsVectorOfPair(std::map<std::string, T>& map_to_flatten)
{
    std::vector<std::pair<std::string, T&>> flatten_result;
    flatten_result.reserve(map_to_flatten.size());
    std::ranges::for_each(map_to_flatten,
                          [&flatten_result](auto& pair)
                          { flatten_result.emplace_back(pair.first, pair.second); });
    return flatten_result;
}
} // namespace

void BendersBase::StoreSubproblemBasis(const std::string& name,
                                       const std::shared_ptr<SubproblemWorker>& worker)
{
    subproblem_basis_cache_.Store(name, *worker->_solver);
}

void BendersBase::TryRestoreSubproblemBasis(const std::string& name,
                                            const std::shared_ptr<SubproblemWorker>& worker)
{
    subproblem_basis_cache_.TryRestore(name, *worker->_solver, _logger);
}

std::shared_ptr<SubproblemWorker> BendersBase::makeSubproblemWorker(
  const std::pair<std::string, VariableMap>& kvp) const
{
    std::shared_ptr<IBendersProblemProvider>
      benders_problem_provider = std::make_shared<BendersProblemFromFile>(
        GetSubproblemPath(kvp.first));
    return std::make_shared<SubproblemWorker>(kvp.second,
                                              SubproblemWeight(_data.nsubproblem, kvp.first),
                                              Options().SOLVER_NAME,
                                              Options().LOG_LEVEL,
                                              solver_log_manager_,
                                              _logger,
                                              _options.PROBLEM_FORMAT,
                                              benders_problem_provider.get());
}

void BendersBase::GetSubproblemCutCache(SubProblemDataMap& subproblem_data_map)
{
    auto&& nameAndVariableMap = mapAsVectorOfPair(coupling_map_);

    std::mutex m;
    std::exception_ptr first_exception;

    selectPolicy(
      [this, &nameAndVariableMap, &m, &subproblem_data_map, &first_exception](auto& policy)
      {
          std::for_each(policy,
                        nameAndVariableMap.begin(),
                        nameAndVariableMap.end(),
                        [this, &m, &subproblem_data_map, &first_exception](
                          const std::pair<std::string, VariableMap>& kvp)
                        {
                            // A parallel execution policy calls std::terminate if an
                            // exception escapes this callable, so any solve failure
                            // must be caught here and rethrown after the loop instead.
                            try
                            {
                                const auto& [name, variables] = kvp;
                                std::shared_ptr<SubproblemWorker> worker = makeSubproblemWorker(
                                  kvp);
                                PlainData::SubProblemData subproblem_data;
                                SolveSubproblem(subproblem_data,
                                                name,
                                                worker,
                                                [this, &name, &worker]
                                                { TryRestoreSubproblemBasis(name, worker); });
                                std::lock_guard guard(m);
                                subproblem_data_map[name] = subproblem_data;
                                StoreSubproblemBasis(name, worker);

                                std::call_once(
                                  variable_indice_once_flag,
                                  [this](const auto& worker_)
                                  { SetSubproblemVariablesIndices(worker_); },
                                  *worker);
                            }
                            catch (...)
                            {
                                std::lock_guard guard(m);
                                if (!first_exception)
                                {
                                    first_exception = std::current_exception();
                                }
                            }
                        });
      },
      shouldParallelize());
    if (first_exception)
    {
        std::rethrow_exception(first_exception);
    }
}

void BendersBase::GetCompactInMemCuts(SubProblemDataMap& subproblem_data_map)
{
    auto&& nameAndVariableMap = mapAsVectorOfPair(coupling_map_);

    for (const auto& [sub, variables]: nameAndVariableMap)
    {
        auto variable_map = coupling_map_[sub];
        double slave_weights = SubproblemWeight(_data.nsubproblem, sub);

        auto subproblem_worker = subproblem_worker_factory_->CreateSubSolverAbstract(sub,
                                                                                     variable_map,
                                                                                     slave_weights);

        PlainData::SubProblemData subproblem_data;
        SolveSubproblem(subproblem_data,
                        sub,
                        subproblem_worker,
                        [this, &sub] { subproblem_worker_factory_->ApplyBasis(sub); });

        subproblem_worker_factory_->GetBasis(sub);

        subproblem_data_map[sub] = subproblem_data;
    }
}

void BendersBase::SolveSubproblem(PlainData::SubProblemData& subproblem_data,
                                  const std::string& name,
                                  const std::shared_ptr<SubproblemWorker>& worker,
                                  const std::function<void()>& post_reset_hook)
{
    Timer subproblem_timer;
    worker->fix_to(_data.x_cut);
    benders_plugin_->OnBendersSubResolutionStart(worker, name);
    if (post_reset_hook && benders_plugin_->ShouldRestoreSubproblemBasis())
    {
        // Must run after OnBendersSubResolutionStart has reset the (possibly
        // shared, skeleton-cached) solver's rows back to this subproblem's own
        // structure, otherwise a warm-start basis sized for a different
        // subproblem's row count can be applied to the solver.
        post_reset_hook();
    }

    int num_micro_iter(0);
    if (_options.MICRO_ITERATIONS)
    {
        bool added_rows = true;
        benders_plugin_->OnBendersMicroIterationStart();
        while (added_rows)
        {
            auto t1 = std::chrono::steady_clock::now();
            worker->solve(subproblem_data.lpstatus,
                          _options.OUTPUTROOT,
                          _options.LAST_MASTER_MPS + MPS_SUFFIX,
                          _writer);

            auto t2 = std::chrono::steady_clock::now();
            auto elapsed_microseconds = std::chrono::duration_cast<std::chrono::microseconds>(t2
                                                                                              - t1)
                                          .count();

            num_micro_iter++;
            benders_plugin_->OnBendersMicroIterationEnd(name,
                                                        added_rows,
                                                        std::to_string(elapsed_microseconds),
                                                        _data.it,
                                                        num_micro_iter);
        }
    }
    else
    {
        worker->solve(subproblem_data.lpstatus,
                      _options.OUTPUTROOT,
                      _options.LAST_MASTER_MPS + MPS_SUFFIX,
                      _writer);
    }

    worker->get_value(subproblem_data.subproblem_cost);

    worker->get_subgradient(subproblem_data.var_name_and_subgradient);

    worker->get_splex_num_of_ite_last(subproblem_data.simplex_iter);
    subproblem_data.subproblem_timer = subproblem_timer.elapsed();

    benders_plugin_->OnBendersSubResolutionEnd();
}

void BendersBase::SetSubproblemVariablesIndices(const SubproblemWorker& subproblem)
{
    auto&& col_names = subproblem._solver->get_col_names();
    criterion_computation_.SearchVariables(col_names);
}

void BendersBase::SetSubproblemsVariablesIndices()
{
    if (!subproblem_map.empty())
    {
        auto subproblem = subproblem_map.begin();
        SetSubproblemVariablesIndices(*subproblem->second);
    }
}

void compute_cut_val(const Point& var_name_subgradient, const Point& x_cut, Point& s)
{
    for (const auto& [cand_name, cand_value]: x_cut)
    {
        const auto cand_name_and_subgradient = var_name_subgradient.find(cand_name);
        if (cand_name_and_subgradient != var_name_subgradient.end())
        {
            s[cand_name] += cand_name_and_subgradient->second;
        }
    }
}

/*!
 *  \brief Add aggregated cut to Master Problem and store it in a set
 *
 *  Method to add aggregated cut from subproblems to Master Problem and store
 * it in a map linking each subproblem to its set of non-aggregated cut
 *
 *  \param subproblem_data_map : map storing all cuts information for each
 * subproblem
 */
void BendersBase::compute_cut_aggregate(const SubProblemDataMap& subproblem_data_map)
{
    Point s;
    double rhs(0);
    for (const auto& [name, subproblem_data]: subproblem_data_map)
    {
        _data.ub += subproblem_data.subproblem_cost;
        rhs += subproblem_data.subproblem_cost;

        compute_cut_val(subproblem_data.var_name_and_subgradient, _data.x_cut, s);

        relevantIterationData_.last._cut_trace[name] = subproblem_data;
    }
    _master->add_cut(s, _data.x_cut, rhs);
}

void BendersBase::build_all_aggregated_cuts(
  const std::vector<SubProblemNamesInCut>& subproblem_names,
  const std::vector<SubProblemDataMap>& gathered_subproblem_map)
{
    std::vector<int> subproblem_ids_per_cut;
    for (const auto& subproblem_names_in_cut: subproblem_names)
    {
        Point s;
        double rhs{0};
        std::vector<int> subproblem_ids_per_cut;

        for (const auto& [sub_problem_name, position_in_gathered]: subproblem_names_in_cut)
        {
            subproblem_ids_per_cut.push_back(_problem_to_id[sub_problem_name]);

            auto subproblem_data_pair = gathered_subproblem_map[position_in_gathered].find(
              sub_problem_name);

            if (subproblem_data_pair != gathered_subproblem_map[position_in_gathered].end())
            {
                auto& subproblem_data = subproblem_data_pair->second;
                _data.ub += subproblem_data.subproblem_cost;
                rhs += subproblem_data.subproblem_cost;
                compute_cut_val(subproblem_data.var_name_and_subgradient, _data.x_cut, s);
                relevantIterationData_.last._cut_trace[sub_problem_name] = subproblem_data;
            }
        }

        _master->addGroupSubproblemCut(subproblem_ids_per_cut, s, _data.x_cut, rhs);
    }
}

/*!
 *  \brief Add cut to Master Problem and store the cut in a set
 *
 *  Method to add cut from a subproblem to the Master Problem and store this
 * cut in a map linking each subproblem to its set of cuts.
 *
 *  \param all_package : vector storing all cuts information for each
 * subproblem problem
 *
 */
void BendersBase::compute_cut(const SubProblemDataMap& subproblem_data_map)
{
    // current_outer_loop_criterion_ = 0.0;
    for (const auto& [subproblem_name, subproblem_data]: subproblem_data_map)
    {
        _data.ub += subproblem_data.subproblem_cost;

        _master->addSubproblemCut(_problem_to_id[subproblem_name],
                                  subproblem_data.var_name_and_subgradient,
                                  _data.x_cut,
                                  subproblem_data.subproblem_cost);

        relevantIterationData_.last._cut_trace[subproblem_name] = subproblem_data;
    }
}

int BendersBase::SetAggregation(int max_aggregation) const
{
    if (max_aggregation < _options.NB_CUTS_PER_ITER)
    {
        std::string logging_str = "NB_CUTS_PER_ITER : " + std::to_string(_options.NB_CUTS_PER_ITER)
                                  + " is larger than the number of subproblems solved at this "
                                    "iteration : "
                                  + std::to_string(max_aggregation) + "setting NB_CUTS_PER_ITER to "
                                  + std::to_string(max_aggregation);
        _logger->display_message(logging_str);
        return max_aggregation;
    }
    else if (_options.NB_CUTS_PER_ITER <= 0)
    {
        std::string logging_str = "NB_CUTS_PER_ITER is <= 0. By default it will be equal to : "
                                  + std::to_string(max_aggregation);
        _logger->display_message(logging_str);
        return max_aggregation;
    }
    return _options.NB_CUTS_PER_ITER;
}

/*!
 *  \brief Add cuts in master problem
 *
 *  \param subproblem_data_map : storage of every subproblem information
 */
void BendersBase::BuildCutFull(const SubProblemDataMap& subproblem_data_map)
{
    check_status(subproblem_data_map);
    if (_options.NB_CUTS_PER_ITER)
    {
        compute_cut_aggregate(subproblem_data_map);
    }
    else
    {
        compute_cut(subproblem_data_map);
    }
}

LogData BendersBase::build_log_data_from_data() const
{
    auto logData = FinalLogData();
    logData.optimality_gap = _options.ABSOLUTE_GAP;
    logData.relative_gap = _options.RELATIVE_GAP;
    logData.max_iterations = _options.MAX_ITERATIONS;
    return logData;
}

LogData BendersBase::FinalLogData() const
{
    LogData result;
    result.it = _data.it + iterations_before_resume;
    result.best_it = _data.best_it + iterations_before_resume;

    result.subproblem_cost = best_iteration_data.subproblem_cost;
    result.invest_cost = best_iteration_data.invest_cost;
    result.cumulative_number_of_subproblem_resolved
      = _data.cumulative_number_of_subproblem_solved
        + cumulative_number_of_subproblem_resolved_before_resume;

    return result;
}

void BendersBase::post_run_actions() const
{
    LogData logData = build_log_data_from_data();

    _logger->log_stop_criterion_reached(_data.stopping_criterion);
    _logger->log_at_ending(logData);
}

void BendersBase::SaveCurrentIterationInOutputFile() const
{
    if (!_options.EXTERNAL_LOOP_OPTIONS.DO_OUTER_LOOP)
    {
        auto& LastWorkerMasterData = relevantIterationData_.last;
        if (LastWorkerMasterData._valid)
        {
            _writer->write_iteration(iteration(LastWorkerMasterData),
                                     _data.it + iterations_before_resume);
            _writer->dump();
        }
    }
}

void BendersBase::SaveCurrentOuterLoopIterationInOutputFile() const
{
    auto& LastWorkerMasterData = relevantIterationData_.last;
    if (LastWorkerMasterData._valid)
    {
        _writer->write_iteration(iteration(LastWorkerMasterData),
                                 _data.criteria_current_iteration_data.benders_num_run);
        _writer->dump();
    }
}

void BendersBase::SaveSolutionInOutputFile() const
{
    _writer->write_solution(solution());
    _writer->dump();
}

void BendersBase::SaveOuterLoopSolutionInOutputFile() const
{
    _writer->write_solution(GetOuterLoopSolution());
    _writer->dump();
}

Output::CandidatesVec candidates_data(const WorkerMasterData& masterDataPtr_l)
{
    Output::CandidatesVec candidates_vec;
    for (const auto& [cand_name, cand_value]: masterDataPtr_l.get_x_cut())
    {
        Output::CandidateData candidate_data;
        candidate_data.name = cand_name;
        candidate_data.invest = cand_value;
        candidate_data.min = masterDataPtr_l.get_min_invest()[cand_name];
        candidate_data.max = masterDataPtr_l.get_max_invest()[cand_name];
        candidates_vec.push_back(candidate_data);
    }

    return candidates_vec;
}

Output::Iteration BendersBase::iteration(const WorkerMasterData& masterDataPtr_l) const
{
    Output::Iteration iteration;
    iteration.master_duration = masterDataPtr_l._master_duration;
    iteration.subproblem_duration = masterDataPtr_l._subproblem_duration;
    iteration.lb = masterDataPtr_l._lb;
    iteration.ub = masterDataPtr_l._ub;
    iteration.best_ub = masterDataPtr_l._best_ub;
    iteration.optimality_gap = masterDataPtr_l._best_ub - masterDataPtr_l._lb;
    iteration.relative_gap = (masterDataPtr_l._best_ub - masterDataPtr_l._lb)
                             / masterDataPtr_l._best_ub;
    iteration.investment_cost = masterDataPtr_l._invest_cost;
    iteration.operational_cost = masterDataPtr_l._operational_cost;
    iteration.overall_cost = masterDataPtr_l._invest_cost + masterDataPtr_l._operational_cost;
    iteration.candidates = candidates_data(masterDataPtr_l);
    iteration.cumulative_number_of_subproblem_resolved
      = _data.cumulative_number_of_subproblem_solved
        + cumulative_number_of_subproblem_resolved_before_resume;
    return iteration;
}

void BendersBase::SetPlugin(std::shared_ptr<BendersPlugin> benders_plugin)
{
    benders_plugin_ = benders_plugin;
}

Output::SolutionData BendersBase::solution() const
{
    auto solution_data = BendersSolution();
    solution_data.best_it = _data.best_it + iterations_before_resume;

    return solution_data;
}

void BendersBase::UpdateOuterLoopSolution()
{
    outer_loop_solution_data_ = BendersSolution();
    outer_loop_solution_data_.best_it = _data.criteria_current_iteration_data.benders_num_run;
}

Output::SolutionData BendersBase::GetOuterLoopSolution() const
{
    return outer_loop_solution_data_;
}

Output::SolutionData BendersBase::BendersSolution() const
{
    Output::SolutionData solution_data;
    solution_data.nbWeeks_p = _totalNbProblems;
    solution_data.problem_status = status_from_criterion();
    const auto optimal_gap(_data.best_ub - _data.lb);
    const auto relative_gap(optimal_gap / _data.best_ub);

    if (IsResumeMode())
    {
        // solution may not be in relevantIterationData_
        Output::CandidatesVec candidates_vec;
        std::transform(best_iteration_data.x_cut.cbegin(),
                       best_iteration_data.x_cut.cend(),
                       std::back_inserter(candidates_vec),
                       [this](
                         const std::pair<std::string, double>& name_invest) -> Output::CandidateData
                       {
                           const auto& [name, invest] = name_invest;
                           return {name,
                                   invest,
                                   best_iteration_data.min_invest.at(name),
                                   best_iteration_data.max_invest.at(name)};
                       });
        solution_data.solution = {best_iteration_data.master_time,
                                  best_iteration_data.subproblem_time,
                                  best_iteration_data.lb,
                                  best_iteration_data.ub,
                                  best_iteration_data.best_ub,
                                  optimal_gap,
                                  relative_gap,
                                  best_iteration_data.invest_cost,
                                  best_iteration_data.subproblem_cost,
                                  best_iteration_data.invest_cost
                                    + best_iteration_data.subproblem_cost,
                                  candidates_vec,
                                  0};
    }
    else
    {
        const auto& best_iteration_worker_master_data = relevantIterationData_.best;
        solution_data.solution = iteration(best_iteration_worker_master_data);
        solution_data.solution.optimality_gap = optimal_gap;
        solution_data.solution.relative_gap = relative_gap;
    }
    solution_data.stopping_criterion = criterion_to_str(_data.stopping_criterion);
    return solution_data;
}

std::string BendersBase::status_from_criterion() const
{
    switch (_data.stopping_criterion)
    {
    case StoppingCriterion::absolute_gap:
    case StoppingCriterion::relative_gap:
        return Output::OPTIMAL_C;
    case StoppingCriterion::max_iteration:
    case StoppingCriterion::timelimit:
        return Output::LIMIT_REACHED_C;
    default:
        return Output::ERROR_C;
    }
}

/*!
 *  \brief Get path to subproblem mps file from options
 */
std::filesystem::path BendersBase::GetSubproblemPath(const std::string& slave_name) const
{
    return std::filesystem::path(_options.INPUTROOT) / slave_name;
}

/*!
 *  \brief Return subproblem weight value
 *
 *  \param subproblem_count : total number of subproblems
 *
 *  \param name : subproblem name
 */
double BendersBase::SubproblemWeight(int subproblem_count, const std::string& name) const
{
    if (_options.SLAVE_WEIGHT == SUBPROBLEM_WEIGHT_UNIFORM_CST_STR)
    {
        return 1 / static_cast<double>(subproblem_count);
    }
    else if (_options.SLAVE_WEIGHT == SUBPROBLEM_WEIGHT_CST_STR)
    {
        const double weight(_options.SLAVE_WEIGHT_VALUE);
        return 1 / weight;
    }
    else
    {
        return _options.weights.find(name)->second;
    }
}

/*!
 *  \brief Get path to master problem mps file from options
 */
std::filesystem::path BendersBase::get_master_path() const
{
    if (_options.PROBLEM_FORMAT == ProblemFormat::OPTIMIZED && _options.SOLVER_NAME == "XPRESS")
    {
        return std::filesystem::path(_options.INPUTROOT) / (_options.MASTER_NAME + SAVE_SUFFIX);
    }
    else
    {
        return std::filesystem::path(_options.INPUTROOT) / (_options.MASTER_NAME + MPS_SUFFIX);
    }
}

LogData BendersBase::bendersDataToLogData(const CurrentIterationData& data) const
{
    auto optimal_gap(data.best_ub - data.lb);
    return {data.lb,
            data.best_ub,
            data.ub,
            data.it + iterations_before_resume,
            data.best_it + iterations_before_resume,
            data.subproblem_cost,
            data.invest_cost,
            data.x_in,
            data.x_out,
            data.x_cut,
            data.min_invest,
            data.max_invest,
            optimal_gap,
            optimal_gap / data.best_ub,
            _options.MAX_ITERATIONS,
            data.benders_time,
            data.timer_master,
            data.subproblems_walltime,
            data.cumulative_number_of_subproblem_solved
              + cumulative_number_of_subproblem_resolved_before_resume};
}

void BendersBase::set_solver_log_file(const std::filesystem::path& log_file)
{
    solver_log_manager_ = SolverLogManager(log_file);
}

/*!
 *  \brief set the input
 *
 *  \param coupling_map : CouplingMap
 */
void BendersBase::set_input_map(const CouplingMap& coupling_map)
{
    coupling_map_ = coupling_map;
    _totalNbProblems = static_cast<int>(coupling_map_.size());
    _writer->write_nbweeks(_totalNbProblems);
    _data.nsubproblem = _totalNbProblems - 1;
    master_variable_map_ = get_master_variable_map(coupling_map_);
    coupling_map_.erase(get_master_name());
}

std::map<std::string, int> BendersBase::get_master_variable_map(
  const std::map<std::string, std::map<std::string, int>>& input_map) const
{
    const auto it_master(input_map.find(get_master_name()));
    if (it_master == input_map.end())
    {
        _logger->display_message(LOGLOCATION + "UNABLE TO FIND " + get_master_name() + "\n");
        std::exit(1);
    }
    return it_master->second;
}

void BendersBase::free_master()
{
    _master->free();
    master_is_empty_ = true;
}

WorkerMasterPtr BendersBase::get_master() const
{
    return _master;
}

void BendersBase::AddSubproblem(const std::pair<std::string, VariableMap>& kvp)
{
    std::shared_ptr<IBendersProblemProvider>
      benders_problem_provider = std::make_shared<BendersProblemFromFile>(
        GetSubproblemPath(kvp.first));
    subproblem_map[kvp.first] = std::make_shared<SubproblemWorker>(
      kvp.second,
      SubproblemWeight(_data.nsubproblem, kvp.first),
      _options.SOLVER_NAME,
      _options.LOG_LEVEL,
      solver_log_manager_,
      _logger,
      _options.PROBLEM_FORMAT,
      benders_problem_provider.get());
}

void BendersBase::free_subproblems()
{
    for (auto& ptr: subproblem_map)
    {
        ptr.second->free();
    }
}

void BendersBase::MatchProblemToId()
{
    int count = 0;
    for (const auto& problem: coupling_map_)
    {
        _problem_to_id[problem.first] = count;
        count++;
    }
}

void BendersBase::AddSubproblemName(const std::string& name)
{
    subproblems.push_back(name);
}

std::string BendersBase::get_master_name() const
{
    return _options.MASTER_NAME;
}

std::string BendersBase::get_solver_name() const
{
    return _options.SOLVER_NAME;
}

int BendersBase::get_log_level() const
{
    return _options.LOG_LEVEL;
}

bool BendersBase::is_trace() const
{
    return _options.TRACE;
}

Point BendersBase::get_x_cut() const
{
    return _data.x_cut;
}

void BendersBase::set_x_cut(const Point& x_cut)
{
    _data.x_cut = x_cut;
}

Point BendersBase::get_x_out() const
{
    return _data.x_out;
}

void BendersBase::set_x_out(const Point& x_out)
{
    _data.x_out = x_out;
}

double BendersBase::GetSubproblemCost() const
{
    return _data.subproblem_cost;
}

void BendersBase::SetSubproblemCost(const double& subproblem_cost)
{
    _data.subproblem_cost = subproblem_cost;
}

/*!
 *	\brief Update maximum and minimum of simplex iterations
 *
 *	\param subproblem_iterations : number of iterations done with the
 *subproblem
 *
 */
void BendersBase::BoundSimplexIterations(int subproblem_iterations)
{
    _data.max_simplexiter = (_data.max_simplexiter < subproblem_iterations) ? subproblem_iterations
                                                                            : _data.max_simplexiter;
    _data.min_simplexiter = (_data.min_simplexiter > subproblem_iterations) ? subproblem_iterations
                                                                            : _data.min_simplexiter;
}

void BendersBase::ResetSimplexIterationsBounds()
{
    _data.max_simplexiter = 0;
    // Tbb 2020 includes Windows min max defines that's why we don't write
    // std::numeric_limits<int>::max();
    _data.min_simplexiter = (std::numeric_limits<int>::max)();
}

bool BendersBase::IsResumeMode() const
{
    return _options.RESUME;
}

void BendersBase::UpdateMaxNumberIterationResumeMode(int nb_iteration_done)
{
    if (_options.MAX_ITERATIONS == -1)
    {
        return;
    }
    else if (_options.MAX_ITERATIONS - nb_iteration_done <= 0)
    {
        _data.stop = true;
    }
    else
    {
        _options.MAX_ITERATIONS -= nb_iteration_done;
    }
}

double BendersBase::execution_time() const
{
    return _data.benders_time;
}

void BendersBase::ChecksResumeMode()
{
    benders_timer = Timer();
    if (IsResumeMode())
    {
        auto reader = LastIterationReader(LastIterationFile());
        LogData last_iter;
        if (reader.IsLastIterationFileValid())
        {
            const auto [lastIter, bestIter] = reader.LastIterationData();
            best_iteration_data = bestIter;
            last_iter = lastIter;
        }
        else
        {
            best_iteration_data = bendersDataToLogData(_data);
            last_iter = best_iteration_data;
        }
        auto restart_data_printer = LastIterationPrinter(_logger, best_iteration_data, last_iter);
        restart_data_printer.Print();
        UpdateMaxNumberIterationResumeMode(last_iter.it);
        benders_timer = Timer(last_iter.benders_elapsed_time);
        _data.stop = ShouldBendersStop();
        iterations_before_resume = last_iter.it;
        cumulative_number_of_subproblem_resolved_before_resume
          = last_iter.cumulative_number_of_subproblem_resolved;
    }
}

void BendersBase::SaveCurrentBendersData()
{
    LastIterationWriter last_iteration_writer(LastIterationFile());
    const auto last = (_data.it == best_iteration_data.it) ? best_iteration_data
                                                           : bendersDataToLogData(_data);
    last_iteration_writer.SaveBestAndLastIterations(best_iteration_data, last);
    SaveCurrentIterationInOutputFile();
    if (_options.TRACE)
    {
        PrintCurrentIterationCsv();
    }
}

void BendersBase::ClearCurrentIterationCutTrace()
{
    relevantIterationData_.last._cut_trace.clear();
}

void BendersBase::EndWritingInOutputFile() const
{
    _writer->updateEndTime();
    // TODO duration for outer loop
    _writer->write_duration(_data.benders_time);
    if (!_options.EXTERNAL_LOOP_OPTIONS.DO_OUTER_LOOP)
    {
        SaveSolutionInOutputFile();
    }
}

double BendersBase::GetBendersTime() const
{
    return benders_timer.elapsed();
}

void BendersBase::write_basis() const
{
    const auto filename(std::filesystem::path(_options.OUTPUTROOT) / (_options.LAST_MASTER_BASIS));
    _master->write_basis(filename);
}

void BendersBase::MasterChangeRhs(int id_row, double val) const
{
    _master->ChangeRhs(id_row, val);
}

void BendersBase::MasterGetRhs(double& rhs, int id_row) const
{
    _master->GetRhs(&rhs, id_row);
}

void BendersBase::MasterAddRows(const std::vector<char>& qrtype_p,
                                const std::vector<double>& rhs_p,
                                const std::vector<double>& range_p,
                                const std::vector<int>& mstart_p,
                                const std::vector<int>& mclind_p,
                                const std::vector<double>& dmatval_p,
                                const std::vector<std::string>& row_names) const
{
    _master->AddRows(qrtype_p, rhs_p, range_p, mstart_p, mclind_p, dmatval_p, row_names);
}

bool BendersBase::MasterIsEmpty() const
{
    return master_is_empty_;
}

std::vector<double> BendersBase::MasterObjectiveFunctionCoeffs() const
{
    int ncols = _master->_solver->get_ncols();
    std::vector<double> obj(ncols);
    _master->_solver->get_obj(obj.data(), 0, ncols - 1);
    return obj;
}

void BendersBase::MasterRowsCoeffs(std::vector<int>& mstart,
                                   std::vector<int>& mclind,
                                   std::vector<double>& dmatval,
                                   int size,
                                   std::vector<int>& nels,
                                   int first,
                                   int last) const
{
    _master->_solver
      ->get_rows(mstart.data(), mclind.data(), dmatval.data(), size, nels.data(), first, last);
}

int BendersBase::MasterGetNElems() const
{
    return _master->_solver->get_nelems();
}

void BendersBase::SetMasterObjectiveFunctionCoeffsToZeros() const
{
    // assuming that master var id are in [0, size-1]
    auto master_vars_size = master_variable_map_.size();
    std::vector<double> zeros(master_vars_size, 0.0);
    SetMasterObjectiveFunction(zeros.data(), 0, static_cast<int>(master_vars_size) - 1);
}

void BendersBase::SetMasterObjectiveFunction(const double* coeffs, int first, int last) const
{
    assert(last >= first);
    _master->_solver->set_obj(coeffs, first, last);
}

int BendersBase::MasterGetnrows() const
{
    return _master->Getnrows();
}

int BendersBase::MasterGetncols() const
{
    return _master->Getncols();
}

void BendersBase::MasterGetRowType(std::vector<char>& qrtype, int first, int last) const
{
    _master->_solver->get_row_type(qrtype.data(), first, last);
}

WorkerMasterData BendersBase::BestIterationWorkerMaster() const
{
    return relevantIterationData_.best;
}

CurrentIterationData BendersBase::GetCurrentIterationData() const
{
    return _data;
}

CriteriaCurrentIterationData BendersBase::GetOuterLoopData() const
{
    return _data.criteria_current_iteration_data;
}

std::vector<double> BendersBase::GetOuterLoopCriterionAtBestBenders() const
{
    return ((criteria_vector_for_each_iteration_.empty())
              ? std::vector<double>() // Unnamed RVO
              : criteria_vector_for_each_iteration_[_data.best_it - 1]);
}

void BendersBase::init_data(double external_loop_lambda,
                            double external_loop_lambda_min,
                            double external_loop_lambda_max)
{
    benders_timer.restart();
    auto benders_num_run = _data.criteria_current_iteration_data.benders_num_run;
    auto outer_loop_bilevel_best_ub = _data.criteria_current_iteration_data
                                        .outer_loop_bilevel_best_ub;
    init_data();
    _data.criteria_current_iteration_data.criteria.clear();
    _data.criteria_current_iteration_data.benders_num_run = benders_num_run;
    _data.criteria_current_iteration_data.outer_loop_bilevel_best_ub = outer_loop_bilevel_best_ub;
    _data.criteria_current_iteration_data.lambda = external_loop_lambda;
    _data.criteria_current_iteration_data.lambda_min = external_loop_lambda_min;
    _data.criteria_current_iteration_data.lambda_max = external_loop_lambda_max;
}

bool BendersBase::isExceptionRaised() const
{
    return exception_raised_;
}

/*
 * after the 1st loop of the outer loop, we must  re-build the objective
 * function and costs
 */
void BendersBase::UpdateOverallCosts()
{
    auto obj = MasterObjectiveFunctionCoeffs();
    _data.invest_cost = 0;
    for (const auto& [var_name, var_id]: MasterVariables())
    {
        _data.invest_cost += obj[var_id] * _data.x_cut.at(var_name);
    }
    for (int i(0); i < _data.master_only_vars_cut.size(); ++i)
    {
        int col_id = _master->_id_master_only_vars[i];
        _data.invest_cost += obj[col_id] * _data.master_only_vars_cut[i];
    }

    relevantIterationData_.best._invest_cost = _data.invest_cost;
}

void BendersBase::SetBilevelBestub(double bilevel_best_ub)
{
    _data.criteria_current_iteration_data.outer_loop_bilevel_best_ub = bilevel_best_ub;
}

void BendersBase::setCriterionComputationInputs(
  const Benders::Criterion::CriterionInputData& criterion_input_data)
{
    criterion_computation_ = Benders::Criterion::CriterionComputation(criterion_input_data);
}

/*!
 *  \brief  _data.x_in is within the bounds thanks to restoreFeasibility called in
WorkerMaster::get(...). This function helps to avoid x_cut getting inifinitely close to a bound due
to the way it is updated using x_in:
    - Suppose x_in = x_out = 1 in the first iteration
    - Suppose x_out always 0 in the following iterations
    - Then x_cut will be always divided by 2 (if separation_parameter = 0.5) each time, becoming
inifinitely small. At some point we want to round it to the bound to avoid numerical issues. We
reuse the setting MASTER_SOLUTION_TOLERANCE
 */
void BendersBase::roundXCut()
{
    for (auto& kvp: _data.x_cut)
    {
        double value = kvp.second;
        double lb = _data.min_invest.at(kvp.first);
        double ub = _data.max_invest.at(kvp.first);

        if (std::abs(value - lb) < _options.MASTER_SOLUTION_TOLERANCE)
        {
            kvp.second = lb;
        }
        else if (std::abs(value - ub) < _options.MASTER_SOLUTION_TOLERANCE)
        {
            kvp.second = ub;
        }
    }
}

std::map<int, double> BendersBase::GetSubCutTolerance() const
{
    std::map<int, double> subproblem_cut_coefficient_tolerance{};
    for (const auto& subproblem: _problem_to_id)
    {
        subproblem_cut_coefficient_tolerance[subproblem.second] = Options()
                                                                    .CUT_COEFFICIENT_TOLERANCE
                                                                  * SubproblemWeight(
                                                                    _data.nsubproblem,
                                                                    subproblem.first);
    }
    return subproblem_cut_coefficient_tolerance;
}
