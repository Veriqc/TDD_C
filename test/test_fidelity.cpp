#include "QuantumComputation.hpp"
#include "dd/Cir_tn.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace dd;

namespace {

struct InjectedPauliError {
    std::size_t afterGate = 0;
    std::size_t qubit = 0;
    char pauli = 'X';
};

struct ContractionStats {
    TDD tdd{};
    unsigned int maxNode = 0;
    double timeSeconds = 0.0;
};

bool envFlagEnabled(const char* name) {
    const char* value = std::getenv(name);
    return value != nullptr && value[0] != '\0' && std::string(value) != "0";
}

std::size_t envSizeOrDefault(const char* name, const std::size_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || value[0] == '\0') {
        return fallback;
    }
    try {
        return static_cast<std::size_t>(std::stoull(value));
    } catch (...) {
        return fallback;
    }
}

xt::xarray<dd::ComplexValue> stateToArray(const BasisStates& state) {
    switch (state) {
        case BasisStates::zero:
            return {complex_one, complex_zero};
        case BasisStates::one:
            return {complex_zero, complex_one};
        case BasisStates::plus:
            return {complex_SQRT2_2, complex_SQRT2_2};
        case BasisStates::minus:
            return {complex_SQRT2_2, complex_mSQRT2_2};
        case BasisStates::right:
            return {complex_SQRT2_2, complex_iSQRT2_2};
        case BasisStates::left:
            return {complex_SQRT2_2, complex_miSQRT2_2};
    }
    throw std::invalid_argument("Unsupported basis state");
}

std::string readFile(const std::string& filename) {
    std::ifstream fileStream(filename);
    if (!fileStream.is_open()) {
        throw std::runtime_error("Unable to open QASM file: " + filename);
    }

    std::stringstream buffer;
    buffer << fileStream.rdbuf();
    return buffer.str();
}

std::vector<InjectedPauliError> sampleInjectedErrors(
    const qc::QuantumComputation& circuit,
    const std::size_t errorCount,
    const std::uint64_t seed) {
    if (errorCount == 0) {
        return {};
    }
    if (circuit.getNops() == 0) {
        throw std::invalid_argument("Cannot inject errors into an empty circuit");
    }

    std::mt19937_64 generator(seed);
    std::uniform_int_distribution<std::size_t> gateDistribution(0, circuit.getNops() - 1);
    std::uniform_int_distribution<std::size_t> qubitDistribution(0, circuit.getNqubits() - 1);
    std::uniform_int_distribution<int> pauliDistribution(0, 2);

    std::vector<InjectedPauliError> errors;
    errors.reserve(errorCount);

    for (std::size_t index = 0; index < errorCount; ++index) {
        const int pauliIndex = pauliDistribution(generator);
        const char pauli = pauliIndex == 0 ? 'X' : (pauliIndex == 1 ? 'Y' : 'Z');
        errors.push_back({gateDistribution(generator), qubitDistribution(generator), pauli});
    }

    std::stable_sort(errors.begin(), errors.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.afterGate < rhs.afterGate;
    });
    return errors;
}

qc::QuantumComputation buildFaultyCircuit(
    const qc::QuantumComputation& original,
    const std::vector<InjectedPauliError>& errors) {
    qc::QuantumComputation faulty(original.getNqubits(), original.getNcbits());
    faulty = qc::QuantumComputation(original);
    faulty.clear();

    std::size_t errorIndex = 0;
    for (std::size_t gateIndex = 0; gateIndex < original.getNops(); ++gateIndex) {
        faulty.emplace_back(original.at(gateIndex)->clone());
        while (errorIndex < errors.size() && errors[errorIndex].afterGate == gateIndex) {
            const auto qubit = static_cast<qc::Qubit>(errors[errorIndex].qubit);
            switch (errors[errorIndex].pauli) {
                case 'X':
                    faulty.x(qubit);
                    break;
                case 'Y':
                    faulty.y(qubit);
                    break;
                case 'Z':
                    faulty.z(qubit);
                    break;
                default:
                    throw std::logic_error("Unsupported sampled Pauli");
            }
            ++errorIndex;
        }
    }

    return faulty;
}

void appendShiftedOperation(
    qc::QuantumComputation& destination,
    const qc::Operation& operation,
    const qc::Qubit shift) {
    auto shiftedOperation = operation.clone();

    auto shiftedTargets = shiftedOperation->getTargets();
    for (auto& target : shiftedTargets) {
        target = static_cast<qc::Qubit>(target + shift);
    }
    shiftedOperation->setTargets(shiftedTargets);

    qc::Controls shiftedControls;
    for (const auto& control : shiftedOperation->getControls()) {
        shiftedControls.emplace(static_cast<qc::Qubit>(control.qubit + shift), control.type);
    }
    shiftedOperation->setControls(shiftedControls);
    shiftedOperation->setNqubits(destination.getNqubits());
    destination.emplace_back(std::move(shiftedOperation));
}

qc::QuantumComputation buildEvaluationCircuit(
    const qc::QuantumComputation& original,
    const qc::QuantumComputation& faulty) {
    qc::QuantumComputation inverseOriginal(original);
    inverseOriginal.invert();

    const auto systemQubits = static_cast<qc::Qubit>(original.getNqubits());
    qc::QuantumComputation evaluation(2 * original.getNqubits());

    for (qc::Qubit qubit = 0; qubit < systemQubits; ++qubit) {
        evaluation.h(qubit);
        evaluation.cx(qubit, static_cast<qc::Qubit>(systemQubits + qubit));
    }

    for (const auto& op : faulty) {
        appendShiftedOperation(evaluation, *op, systemQubits);
    }
    for (const auto& op : inverseOriginal) {
        appendShiftedOperation(evaluation, *op, systemQubits);
    }

    for (qc::Qubit qubit = 0; qubit < systemQubits; ++qubit) {
        evaluation.cx(qubit, static_cast<qc::Qubit>(systemQubits + qubit));
        evaluation.h(qubit);
    }

    return evaluation;
}

void applyBellPairFriendlyOrder(dd::Package<>& ddpackage, const int qubitCount, const int gateCount) {
    std::map<std::string, int> order;
    const char* modeEnv = std::getenv("TDD_C_BELL_ORDER_MODE");
    const std::string mode = modeEnv == nullptr ? "pair_time" : modeEnv;
    int orderNumber = 0;
    const int systemQubits = qubitCount / 2;

    auto addKey = [&](const std::string& key) {
        order[key] = orderNumber++;
    };

    if (mode == "pair_wire") {
        for (int qubit = 0; qubit < systemQubits; ++qubit) {
            const int partner = systemQubits + qubit;
            for (int time = 0; time <= gateCount; ++time) {
                addKey("x" + std::to_string(qubit) + "_" + std::to_string(time));
            }
            addKey("x" + std::to_string(qubit));
            addKey("y" + std::to_string(qubit));
            for (int time = 0; time <= gateCount; ++time) {
                addKey("x" + std::to_string(partner) + "_" + std::to_string(time));
            }
            addKey("x" + std::to_string(partner));
            addKey("y" + std::to_string(partner));
        }
    } else {
        for (int qubit = 0; qubit < systemQubits; ++qubit) {
            const int partner = systemQubits + qubit;
            for (int time = 0; time <= gateCount; ++time) {
                addKey("x" + std::to_string(qubit) + "_" + std::to_string(time));
                addKey("x" + std::to_string(partner) + "_" + std::to_string(time));
            }
            addKey("x" + std::to_string(qubit));
            addKey("x" + std::to_string(partner));
            addKey("y" + std::to_string(qubit));
            addKey("y" + std::to_string(partner));
        }
    }

    ddpackage.varOrder = std::move(order);
}

TDD makeZeroState(const int qubitCount, std::shared_ptr<dd::Package<>>& ddpackage, const double perQubitScale = 1.0) {
    TensorNetwork tensorNetwork;
    for (int qubit = 0; qubit < qubitCount; ++qubit) {
        xt::xarray<dd::ComplexValue> scaledZero = {dd::ComplexValue{perQubitScale, 0.0}, dd::ComplexValue{0.0, 0.0}};
        tensorNetwork.add_ts(Tensor(scaledZero, {{"x" + std::to_string(qubit) + "_0", 0}}));
    }
    return tensorNetwork.cont(ddpackage);
}

ContractionStats contractWithStats(dd::TensorNetwork* tensorNetwork, std::shared_ptr<dd::Package<>>& ddpackage, const int qubitCount, const double perQubitScale = 1.0) {
    if (!ddpackage) {
        throw std::runtime_error("ddpackage is null");
    }
    if (tensorNetwork->tensors.empty()) {
        throw std::runtime_error("null tensor network");
    }

    const clock_t start = clock();
    const bool trace = envFlagEnabled("TDD_C_FIDELITY_TRACE");
    const std::size_t traceEvery = std::max<std::size_t>(1, envSizeOrDefault("TDD_C_FIDELITY_TRACE_EVERY", 1));
    const std::size_t traceStart = envSizeOrDefault("TDD_C_FIDELITY_TRACE_START", 0);
    const std::size_t totalTensors = tensorNetwork->tensors.size();

    if (trace) {
        std::cerr << "TDD_C_FIDELITY_TRACE_BEGIN"
                  << "\tqubits\t" << qubitCount
                  << "\ttensors\t" << totalTensors
                  << std::endl;
    }

    TDD result = makeZeroState(qubitCount, ddpackage, perQubitScale);
    ddpackage->incRef(result.e);
    unsigned int maxNode = ddpackage->size(result.e);

    if (trace) {
        std::cerr << "TDD_C_FIDELITY_TRACE_STEP"
                  << "\tstep\tinit"
                  << "\tnodes\t" << maxNode
                  << "\tmax_nodes\t" << maxNode
                  << "\telapsed_s\t0"
                  << std::endl;
    }

    std::size_t step = 0;
    for (auto& tensor : tensorNetwork->tensors) {
        const clock_t before = clock();
        if (trace && step >= traceStart && step % traceEvery == 0) {
            std::cerr << "TDD_C_FIDELITY_TRACE_BEFORE"
                      << "\tstep\t" << step
                      << "\tgate\t" << tensor.getName()
                      << "\tindices\t" << tensor.getIndexSet().size()
                      << "\tremaining\t" << (totalTensors - step)
                      << "\tnodes\t" << ddpackage->size(result.e)
                      << "\tmax_nodes\t" << maxNode
                      << "\telapsed_s\t" << static_cast<double>(before - start) / CLOCKS_PER_SEC
                      << std::endl;
        }

        TDD next = ddpackage->cont(result, tensor.to_tdd(ddpackage));
        ddpackage->incRef(next.e);
        ddpackage->decRef(result.e);
        ddpackage->garbageCollect();
        result = next;
        maxNode = std::max(maxNode, ddpackage->size(result.e));

        const clock_t after = clock();
        if (trace && step >= traceStart && step % traceEvery == 0) {
            std::cerr << "TDD_C_FIDELITY_TRACE_AFTER"
                      << "\tstep\t" << step
                      << "\tnodes\t" << ddpackage->size(result.e)
                      << "\tmax_nodes\t" << maxNode
                      << "\tstep_s\t" << static_cast<double>(after - before) / CLOCKS_PER_SEC
                      << "\telapsed_s\t" << static_cast<double>(after - start) / CLOCKS_PER_SEC
                      << std::endl;
        }
        ++step;
    }

    if (trace) {
        const clock_t tracedEnd = clock();
        std::cerr << "TDD_C_FIDELITY_TRACE_END"
                  << "\tsteps\t" << step
                  << "\tmax_nodes\t" << maxNode
                  << "\telapsed_s\t" << static_cast<double>(tracedEnd - start) / CLOCKS_PER_SEC
                  << std::endl;
    }

    const clock_t end = clock();
    return {
        result,
        maxNode,
        static_cast<double>(end - start) / CLOCKS_PER_SEC,
    };
}

dd::Complex amplitudeForZeroState(const dd::Edge<dd::mNode>& edge, dd::Package<>* ddpackage) {
    if (edge.w == dd::Complex::zero) {
        return dd::Complex::zero;
    }
    if (edge.isTerminal()) {
        return edge.w;
    }

    auto amplitude = amplitudeForZeroState(edge.p->e[0], ddpackage);
    if (amplitude == dd::Complex::zero) {
        return amplitude;
    }
    return ddpackage->cn.mulCached(edge.w, amplitude);
}

double squaredMagnitude(const dd::Complex& value) {
    const double real = dd::CTEntry::val(value.r);
    const double imag = dd::CTEntry::val(value.i);
    return real * real + imag * imag;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 4) {
        std::cerr << "Usage: " << argv[0] << " <qasm-file> <error-count> <seed>\n";
        return 1;
    }

    const std::string qasmPath = argv[1];
    const std::size_t errorCount = static_cast<std::size_t>(std::stoull(argv[2]));
    const std::uint64_t seed = static_cast<std::uint64_t>(std::stoull(argv[3]));

    try {
        const auto qasm = readFile(qasmPath);
        const auto originalCircuit = qc::QuantumComputation::fromQASM(qasm);
        const auto sampledErrors = sampleInjectedErrors(originalCircuit, errorCount, seed);
        const auto faultyCircuit = buildFaultyCircuit(originalCircuit, sampledErrors);
        const auto evaluationCircuit = buildEvaluationCircuit(originalCircuit, faultyCircuit);

        auto evaluationCircuitPtr = std::make_shared<qc::QuantumComputation>(evaluationCircuit);
        auto ddPack = std::make_shared<dd::Package<>>(3 * evaluationCircuitPtr->getNqubits());
        auto tensorNetwork = cir_2_tn(evaluationCircuitPtr, ddPack);
        applyBellPairFriendlyOrder(*ddPack, static_cast<int>(evaluationCircuitPtr->getNqubits()), static_cast<int>(evaluationCircuitPtr->getNops()));
        const double perQubitScale = 2.0;
        const auto stats = contractWithStats(&tensorNetwork, ddPack, static_cast<int>(evaluationCircuitPtr->getNqubits()), perQubitScale);

        const auto overlap = amplitudeForZeroState(stats.tdd.e, ddPack.get());
        const double dimension = std::ldexp(1.0, static_cast<int>(originalCircuit.getNqubits()));
        const double totalInitScale = std::pow(perQubitScale, static_cast<int>(evaluationCircuitPtr->getNqubits()));
        const double overlapReal = dd::CTEntry::val(overlap.r) / totalInitScale;
        const double overlapImag = dd::CTEntry::val(overlap.i) / totalInitScale;
        const double traceReal = overlapReal * dimension;
        const double traceImag = overlapImag * dimension;
        const double fidelity = overlapReal * overlapReal + overlapImag * overlapImag;

        std::cout << std::setprecision(17);
        std::cout << "FIDELITY_BEGIN\n";
        std::cout << "qasm\t" << qasmPath << "\n";
        std::cout << "qubits\t" << originalCircuit.getNqubits() << "\n";
        std::cout << "original_gates\t" << originalCircuit.getNops() << "\n";
        std::cout << "faulty_gates\t" << faultyCircuit.getNops() << "\n";
        std::cout << "evaluation_qubits\t" << evaluationCircuit.getNqubits() << "\n";
        std::cout << "evaluation_gates\t" << evaluationCircuit.getNops() << "\n";
        std::cout << "error_count\t" << sampledErrors.size() << "\n";
        std::cout << "seed\t" << seed << "\n";
        for (const auto& error : sampledErrors) {
            std::cout << "ERROR\t" << error.afterGate << "\t" << error.qubit << "\t" << error.pauli << "\n";
        }
        std::cout << "trace_re\t" << traceReal << "\n";
        std::cout << "trace_im\t" << traceImag << "\n";
        std::cout << "fidelity\t" << fidelity << "\n";
        std::cout << "max_nodes\t" << stats.maxNode << "\n";
        std::cout << "time_s\t" << stats.timeSeconds << "\n";
        std::cout << "FIDELITY_END\n";
    } catch (const std::exception& exception) {
        std::cerr << exception.what() << "\n";
        return 1;
    }

    return 0;
}