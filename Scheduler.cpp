//
//  Scheduler.cpp
//  CloudSim
//
//  Created by ELMOOTAZBELLAH ELNOZAHY on 10/20/24.
//

#include "Scheduler.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <unordered_map>

static bool migrating = false;
static unsigned activeMachines = 16;

namespace {
unordered_map<TaskId_t, VMId_t> taskToVm;
vector<array<unsigned, PRIORITY_LEVELS>> prioCounts;

// Map SLA to scheduler priority.
Priority_t getPrio(TaskId_t taskId) {
    switch(RequiredSLA(taskId)) {
        case SLA0:
            return HIGH_PRIORITY;
        case SLA1:
            return MID_PRIORITY;
        case SLA2:
        case SLA3:
        default:
            return LOW_PRIORITY;
    }
}

// Check whether a machine can host a task.
bool machineFits(MachineId_t machineId, TaskId_t taskId, unsigned extraMem) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    if(machine.cpu != RequiredCPUType(taskId))
        return false;
    if(IsTaskGPUCapable(taskId) && !machine.gpus)
        return false;
    return machine.memory_used + extraMem <= machine.memory_size;
}

// Check whether an existing VM can take a task.
bool vmFits(VMId_t vmId, TaskId_t taskId) {
    VMInfo_t vm = VM_GetInfo(vmId);
    if(vm.cpu != RequiredCPUType(taskId))
        return false;
    if(vm.vm_type != RequiredVMType(taskId))
        return false;
    return machineFits(vm.machine_id, taskId, GetTaskMemory(taskId));
}

// High and mid tasks run at top performance.
CPUPerformance_t targetP(TaskId_t taskId) {
    switch(getPrio(taskId)) {
        case HIGH_PRIORITY:
            return P0;
        case MID_PRIORITY:
            return P0;
        case LOW_PRIORITY:
        default:
            return P1;
    }
}

// Keep shorter queues for higher priorities.
unsigned vmLimit(Priority_t prio) {
    switch(prio) {
        case HIGH_PRIORITY:
            return 1;
        case MID_PRIORITY:
            return 2;
        case LOW_PRIORITY:
        default:
            return 4;
    }
}

// See if a VM still has queue space.
bool vmHasRoom(VMId_t vmId, Priority_t prio) {
    return VM_GetInfo(vmId).active_tasks.size() < vmLimit(prio);
}

// Treat running or waking machines as active.
bool isActive(const MachineInfo_t & machine) {
    return machine.active_tasks > 0 || machine.active_vms > 0 || machine.s_state <= S1;
}

// Read base machine performance.
unsigned machinePerf(MachineId_t machineId) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    return machine.performance.empty() ? 0U : machine.performance[0];
}

// Sum remaining work queued on a VM.
uint64_t vmWork(VMId_t vmId) {
    uint64_t backlog = 0;
    for(TaskId_t taskId : VM_GetInfo(vmId).active_tasks)
        backlog += GetTaskInfo(taskId).remaining_instructions;
    return backlog;
}

// Treat a machine as full after this limit.
bool machineHasRoom(MachineId_t machineId, Priority_t prio) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    switch(prio) {
        case HIGH_PRIORITY:
            return machine.active_tasks < machine.num_cpus;
        case MID_PRIORITY:
            return machine.active_tasks < machine.num_cpus * 2U;
        case LOW_PRIORITY:
        default:
            return machine.active_tasks < machine.num_cpus * 3U;
    }
}

// Majority of where pmapper logic is, we score VM based on load and cost
uint64_t scoreVm(VMId_t vmId, TaskId_t taskId, Priority_t prio) {
    VMInfo_t vm = VM_GetInfo(vmId);
    MachineInfo_t machine = Machine_GetInfo(vm.machine_id);
    uint64_t queue_penalty = static_cast<uint64_t>(vm.active_tasks.size()) * 10000000ULL;
    uint64_t backlog_penalty = vmWork(vmId) / 1000ULL;
    uint64_t machine_load_penalty = static_cast<uint64_t>(machine.active_tasks) * 2000000ULL;
    uint64_t memory_penalty =
        static_cast<uint64_t>(machine.memory_used + GetTaskMemory(taskId)) * 1000ULL / max(1U, machine.memory_size);
    uint64_t perf_bonus = static_cast<uint64_t>(machinePerf(vm.machine_id)) * 500ULL;
    uint64_t active_bonus = isActive(machine) ? 12000000ULL : 0ULL;
    uint64_t score = queue_penalty + backlog_penalty + machine_load_penalty + memory_penalty;

    if(prio == HIGH_PRIORITY)
        score += queue_penalty * 2ULL;
    else if(prio == MID_PRIORITY)
        score += queue_penalty;

    if(score > perf_bonus)
        score -= perf_bonus;
    else
        score = 0ULL;

    return score > active_bonus ? score - active_bonus : 0ULL;
}

// Score opening a new VM on a machine.
uint64_t scoreMachine(MachineId_t machineId, TaskId_t taskId, Priority_t prio) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    uint64_t machine_load_penalty = static_cast<uint64_t>(machine.active_tasks) * 3000000ULL;
    uint64_t vm_penalty = static_cast<uint64_t>(machine.active_vms) * 1500000ULL;
    uint64_t memory_penalty =
        static_cast<uint64_t>(machine.memory_used + GetTaskMemory(taskId) + VM_MEMORY_OVERHEAD) * 1000ULL /
        max(1U, machine.memory_size);
    uint64_t perf_bonus = static_cast<uint64_t>(machinePerf(machineId)) * 1000ULL;
    uint64_t wake_penalty = isActive(machine) ? 0ULL : 30000000ULL;
    uint64_t energy_penalty =
        static_cast<uint64_t>(machine.s_states[machine.s_state]) * 200000ULL +
        static_cast<uint64_t>(machine.p_states[targetP(taskId)]) * machine.num_cpus * 10000ULL;
    uint64_t score = machine_load_penalty + vm_penalty + memory_penalty + wake_penalty + energy_penalty;

    if(prio == HIGH_PRIORITY && machine.active_tasks >= machine.num_cpus)
        score += 30000000ULL;
    if(prio == MID_PRIORITY && machine.active_tasks >= machine.num_cpus * 2U)
        score += 15000000ULL;

    return score > perf_bonus ? score - perf_bonus : 0ULL;
}

// Set one P-state across all cores on a machine.
void setPower(MachineId_t machineId, CPUPerformance_t pState, MachineState_t idleState) {
    (void) idleState;
    MachineInfo_t machine = Machine_GetInfo(machineId);
    if(machine.active_tasks > 0 || machine.active_vms > 0) {
        for(unsigned core = 0; core < machine.num_cpus; core++)
            Machine_SetCorePerformance(machineId, core, pState);
    }
}

// Pick the best existing VM, with a fallback if queues are full.
void pickVmChoice(const vector<VMId_t> & vms, TaskId_t taskId, Priority_t prio,
                  VMId_t & bestVm, uint64_t & bestScore, bool & foundVm,
                  VMId_t & fallbackVm, uint64_t & fallbackScore, bool & foundFallback) {
    for(VMId_t vmId : vms) {
        if(!vmFits(vmId, taskId))
            continue;

        uint64_t score = scoreVm(vmId, taskId, prio);
        if(!foundFallback || score < fallbackScore) {
            fallbackVm = vmId;
            fallbackScore = score;
            foundFallback = true;
        }

        if(!vmHasRoom(vmId, prio))
            continue;
        if(!machineHasRoom(VM_GetInfo(vmId).machine_id, prio))
            continue;

        if(!foundVm || score < bestScore) {
            bestVm = vmId;
            bestScore = score;
            foundVm = true;
        }
    }
}

// Pick the best machine for opening a new VM.
MachineId_t pickMachine(const vector<MachineId_t> & machines, TaskId_t taskId, Priority_t prio, bool requireRoom) {
    MachineId_t bestId = numeric_limits<MachineId_t>::max();
    uint64_t bestScore = numeric_limits<uint64_t>::max();

    for(MachineId_t machineId : machines) {
        if(!machineFits(machineId, taskId, GetTaskMemory(taskId) + VM_MEMORY_OVERHEAD))
            continue;
        if(!isActive(Machine_GetInfo(machineId)))
            continue;
        if(requireRoom && !machineHasRoom(machineId, prio))
            continue;

        uint64_t score = scoreMachine(machineId, taskId, prio);
        if(score < bestScore) {
            bestScore = score;
            bestId = machineId;
        }
    }

    return bestId;
}

// Pick the right P-state for a machine from active priorities.
CPUPerformance_t pickP(MachineId_t machineId) {
    if(prioCounts[machineId][HIGH_PRIORITY] > 0)
        return P0;
    if(prioCounts[machineId][MID_PRIORITY] > 0)
        return P1;
    return P2;
}

}

void Scheduler::Init() {
    SimOutput("Scheduler::Init(): Total number of machines is " + to_string(Machine_GetTotal()), 3);
    SimOutput("Scheduler::Init(): Initializing scheduler", 1);

    taskToVm.clear();
    vms.clear();
    machines.clear();
    prioCounts.assign(Machine_GetTotal(), {0, 0, 0});

    activeMachines = Machine_GetTotal();
    for(unsigned i = 0; i < activeMachines; i++)
        machines.push_back(MachineId_t(i));

    for(MachineId_t machineId : machines) {
        setPower(machineId, P2, S0);
    }

    SimOutput("Scheduler::Init(): Ready machines = " + to_string(machines.size()), 3);
}

void Scheduler::MigrationComplete(Time_t time, VMId_t vmId) {
    SimOutput("Scheduler::MigrationComplete(): VM " + to_string(vmId) + " finished migration at " +
              to_string(time), 3);
}

void Scheduler::NewTask(Time_t now, TaskId_t taskId) {
    Priority_t prio = getPrio(taskId);
    SetTaskPriority(taskId, prio);

    // Compare reusing a VM against opening a new one.
    VMId_t bestVm = 0;
    uint64_t bestVmScore = numeric_limits<uint64_t>::max();
    bool foundVm = false;
    VMId_t fallbackVm = 0;
    uint64_t fallbackVmScore = numeric_limits<uint64_t>::max();
    bool foundFallback = false;
    pickVmChoice(vms, taskId, prio, bestVm, bestVmScore, foundVm, fallbackVm, fallbackVmScore, foundFallback);

    MachineId_t machineId = pickMachine(machines, taskId, prio, true);
    if(machineId == numeric_limits<MachineId_t>::max()) {
        machineId = pickMachine(machines, taskId, prio, false);
    }

    uint64_t machineScore = machineId == numeric_limits<MachineId_t>::max() ?
        numeric_limits<uint64_t>::max() : scoreMachine(machineId, taskId, prio);

    if(foundVm && (machineId == numeric_limits<MachineId_t>::max() || bestVmScore <= machineScore)) {
        MachineId_t hostId = VM_GetInfo(bestVm).machine_id;
        setPower(hostId, targetP(taskId), S0);
        VM_AddTask(bestVm, taskId, prio);
        taskToVm[taskId] = bestVm;
        prioCounts[hostId][prio]++;
        SimOutput("Scheduler::NewTask(): PMapper assigned task " + to_string(taskId) +
                  " to existing VM " + to_string(bestVm), 3);
        return;
    }

    if(machineId == numeric_limits<MachineId_t>::max() && foundFallback) {
        MachineId_t hostId = VM_GetInfo(fallbackVm).machine_id;
        setPower(hostId, targetP(taskId), S0);
        VM_AddTask(fallbackVm, taskId, prio);
        taskToVm[taskId] = fallbackVm;
        prioCounts[hostId][prio]++;
        SimOutput("Scheduler::NewTask(): PMapper fallback assigned task " + to_string(taskId) +
                  " to existing VM " + to_string(fallbackVm), 2);
        return;
    }

    if(machineId == numeric_limits<MachineId_t>::max()) {
        ThrowException("Scheduler::NewTask(): No compatible machine found for task ", taskId);
        return;
    }

    // Otherwise open a new VM on the chosen machine.
    VMId_t newVm = VM_Create(RequiredVMType(taskId), RequiredCPUType(taskId));
    VM_Attach(newVm, machineId);
    setPower(machineId, targetP(taskId), S0);
    vms.push_back(newVm);

    VM_AddTask(newVm, taskId, prio);
    taskToVm[taskId] = newVm;
    prioCounts[machineId][prio]++;
    SimOutput("Scheduler::NewTask(): Created VM " + to_string(newVm) + " on machine " +
              to_string(machineId) + " for task " + to_string(taskId) + " at time " + to_string(now), 2);
}

void Scheduler::PeriodicCheck(Time_t now) {
    for(MachineId_t machineId : machines) {
        MachineInfo_t machine = Machine_GetInfo(machineId);
        if(machine.active_tasks == 0) {
            setPower(machineId, P2, S0);
            continue;
        }

        setPower(machineId, pickP(machineId), S0);
    }

    (void) now;
}

void Scheduler::Shutdown(Time_t time) {
    for(VMId_t vmId : vms) {
        if(!VM_GetInfo(vmId).active_tasks.empty())
            continue;
        VM_Shutdown(vmId);
    }
    SimOutput("SimulationComplete(): Finished!", 4);
    SimOutput("SimulationComplete(): Time is " + to_string(time), 4);
}

void Scheduler::TaskComplete(Time_t now, TaskId_t taskId) {
    auto it = taskToVm.find(taskId);
    if(it != taskToVm.end()) {
        VMId_t vmId = it->second;
        MachineId_t machineId = VM_GetInfo(vmId).machine_id;
        Priority_t prio = static_cast<Priority_t>(GetTaskPriority(taskId));
        taskToVm.erase(it);
        if(machineId < prioCounts.size() && prioCounts[machineId][prio] > 0)
            prioCounts[machineId][prio]--;

        if(VM_GetInfo(vmId).active_tasks.empty()) {
            VM_Shutdown(vmId);
            vms.erase(remove(vms.begin(), vms.end(), vmId), vms.end());
        }

        setPower(machineId, pickP(machineId), S0);
    }
    SimOutput("Scheduler::TaskComplete(): Task " + to_string(taskId) + " is complete at " + to_string(now), 4);
}

// Public interface below

static Scheduler Scheduler;

void InitScheduler() {
    SimOutput("InitScheduler(): Initializing scheduler", 4);
    Scheduler.Init();
}

void HandleNewTask(Time_t time, TaskId_t taskId) {
    SimOutput("HandleNewTask(): Received new task " + to_string(taskId) + " at time " + to_string(time), 4);
    Scheduler.NewTask(time, taskId);
}

void HandleTaskCompletion(Time_t time, TaskId_t taskId) {
    SimOutput("HandleTaskCompletion(): Task " + to_string(taskId) + " completed at time " + to_string(time), 4);
    Scheduler.TaskComplete(time, taskId);
}

void MemoryWarning(Time_t time, MachineId_t machineId) {
    SimOutput("MemoryWarning(): Overflow at " + to_string(machineId) + " was detected at time " + to_string(time), 0);
}

void MigrationDone(Time_t time, VMId_t vmId) {
    SimOutput("MigrationDone(): Migration of VM " + to_string(vmId) + " was completed at time " + to_string(time), 4);
    Scheduler.MigrationComplete(time, vmId);
    migrating = false;
}

void SchedulerCheck(Time_t time) {
    SimOutput("SchedulerCheck(): SchedulerCheck() called at " + to_string(time), 4);
    Scheduler.PeriodicCheck(time);
}

void SimulationComplete(Time_t time) {
    cout << "SLA violation report" << endl;
    cout << "SLA0: " << GetSLAReport(SLA0) << "%" << endl;
    cout << "SLA1: " << GetSLAReport(SLA1) << "%" << endl;
    cout << "SLA2: " << GetSLAReport(SLA2) << "%" << endl;
    cout << "Total Energy " << Machine_GetClusterEnergy() << "KW-Hour" << endl;
    cout << "Simulation run finished in " << double(time)/1000000 << " seconds" << endl;
    SimOutput("SimulationComplete(): Simulation finished at time " + to_string(time), 4);

    Scheduler.Shutdown(time);
}

void SLAWarning(Time_t time, TaskId_t taskId) {
    SimOutput("SLAWarning(): Task " + to_string(taskId) + " violated SLA at time " + to_string(time), 1);
}

void StateChangeComplete(Time_t time, MachineId_t machineId) {
    SimOutput("StateChangeComplete(): Machine " + to_string(machineId) + " finished state change at " +
              to_string(time), 4);
}
