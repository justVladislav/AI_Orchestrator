#pragma once

#include "ai/application/catalog/IExecutionProfileRepository.hpp"
#include "ai/application/catalog/IModelRepository.hpp"
#include "ai/application/catalog/IProviderRepository.hpp"
#include "ai/application/execution/IWorkflowResolver.hpp"

#include <unordered_map>

namespace ai::application {

/**
 * Concrete provider-neutral registry/router. Composition roots (currently
 * only BackendRuntime) register one IWorkflowRunner per workflowId - the
 * Mock runner under kMockWorkflowId, and (only when a real provider adapter
 * is compiled in) the production runner under kExecutionProfileWorkflowId -
 * then hand this object to RunManager as an IWorkflowResolver&.
 *
 * WorkflowRouter never owns a runner: registerRunner() stores a raw
 * reference. Registered runners must outlive both this router and every
 * RunManager built on it - BackendRuntime's member declaration order
 * guarantees this the same way it already guarantees storage outlives the
 * services built on it.
 */
class WorkflowRouter final : public IWorkflowResolver {
public:
    WorkflowRouter(
        IExecutionProfileRepository& profiles,
        IProviderRepository& providers,
        IModelRepository& models);

    /**
     * L4-h A2: with requireAgentToolAdmission == true, every production plan this router returns (a per-Run roster, a saved profile, the
     * default profile) is also refused when a member that RUNS AN AGENT SESSION is not allowed by the per-model agent-tool admission policy
     * (AgentToolAdmission.hpp) over the provider and model read now; the refusal carries the policy's own agent_admission.* code and fixed
     * message and happens before any Run exists. Agent members: the only member of a single-assignment Manifest; in a Manifest roster the
     * lead Architect and every workspaceAccess member; in a legacy execution-profile roster only workspaceAccess members. Ordinary
     * IProviderClient stages, the Mock plan, Chat, Comparison and compaction never need it. The three-argument constructor is the same
     * router with the requirement OFF (the old behaviour exactly). The value is kept by value; set at construction only.
     */
    WorkflowRouter(
        IExecutionProfileRepository& profiles,
        IProviderRepository& providers,
        IModelRepository& models,
        bool requireAgentToolAdmission);

    void registerRunner(std::string workflowId, IWorkflowRunner& runner);

    [[nodiscard]] common::Result<ResolvedExecutionPlan> resolvePlan(
        const StartRunRequest& request) const override;
    common::Result<std::reference_wrapper<IWorkflowRunner>> runnerFor(
        const std::string& workflowId) override;

private:
    IExecutionProfileRepository& profiles_;
    IProviderRepository& providers_;
    IModelRepository& models_;
    bool requireAgentToolAdmission_ {false};
    std::unordered_map<std::string, IWorkflowRunner*> runners_;
};

} // namespace ai::application
