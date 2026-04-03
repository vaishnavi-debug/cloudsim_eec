//
//  Scheduler.cpp
//  CloudSim
//
//  Created by ELMOOTAZBELLAH ELNOZAHY on 10/20/24.
//

#include "Scheduler.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <unordered_map>

static bool migrating = false;
static unsigned active_machines = 16;

namespace {
unordered_map<TaskId_t, VMId_t> task_to_vm;
vector<array<unsigned, PRIORITY_LEVELS>> machine_priority_counts;

Priority_t GetPriorityForTask(TaskId_t task_id) {
    switch(RequiredSLA(task_id)) {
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

bool IsMachineCompatibleForTask(MachineId_t machine_id, TaskId_t task_id, unsigned extra_memory) {
    MachineInfo_t machine = Machine_GetInfo(machine_id);
    if(machine.cpu != RequiredCPUType(task_id))
        return false;
    if(IsTaskGPUCapable(task_id) && !machine.gpus)
        return false;
    return machine.memory_used + extra_memory <= machine.memory_size;
}

bool IsVmCompatibleForTask(VMId_t vm_id, TaskId_t task_id) {
    VMInfo_t vm = VM_GetInfo(vm_id);
    if(vm.cpu != RequiredCPUType(task_id))
        return false;
    if(vm.vm_type != RequiredVMType(task_id))
        return false;
    return IsMachineCompatibleForTask(vm.machine_id, task_id, GetTaskMemory(task_id));
}

unsigned CountTasksAtOrAbovePriority(const VMInfo_t & vm, Priority_t priority) {
    unsigned count = 0;
    for(TaskId_t active_task : vm.active_tasks) {
        if(GetTaskPriority(active_task) <= priority)
            count++;
    }
    return count;
}

uint64_t TotalRemainingInstructions(const VMInfo_t & vm) {
    uint64_t backlog = 0;
    for(TaskId_t active_task : vm.active_tasks)
        backlog += GetTaskInfo(active_task).remaining_instructions;
    return backlog;
}

unsigned CountMachineTasksAtPriority(MachineId_t machine_id, Priority_t priority) {
    if(machine_id >= machine_priority_counts.size())
        return 0;
    return machine_priority_counts[machine_id][priority];
}

unsigned CountCompatibleMachinesWithPerformance(TaskId_t task_id, unsigned performance) {
    unsigned count = 0;
    for(unsigned machine_index = 0; machine_index < Machine_GetTotal(); machine_index++) {
        MachineId_t machine_id = MachineId_t(machine_index);
        if(!IsMachineCompatibleForTask(machine_id, task_id, 0))
            continue;
        MachineInfo_t machine = Machine_GetInfo(machine_id);
        unsigned machine_perf = machine.performance.empty() ? 0U : machine.performance[0];
        if(machine_perf == performance)
            count++;
    }
    return count;
}

unsigned BestCompatiblePerformance(TaskId_t task_id) {
    unsigned best = 0;
    for(unsigned machine_index = 0; machine_index < Machine_GetTotal(); machine_index++) {
        MachineId_t machine_id = MachineId_t(machine_index);
        if(!IsMachineCompatibleForTask(machine_id, task_id, 0))
            continue;
        MachineInfo_t machine = Machine_GetInfo(machine_id);
        best = max(best, machine.performance.empty() ? 0U : machine.performance[0]);
    }
    return best;
}

bool IsReservedMidPriorityMachine(MachineId_t machine_id, TaskId_t task_id) {
    unsigned best_perf = BestCompatiblePerformance(task_id);
    if(best_perf == 0)
        return false;
    if(CountCompatibleMachinesWithPerformance(task_id, best_perf) < 8)
        return false;

    MachineInfo_t machine = Machine_GetInfo(machine_id);
    unsigned machine_perf = machine.performance.empty() ? 0U : machine.performance[0];
    if(machine_perf != best_perf)
        return false;

    MachineId_t reserved_machine = numeric_limits<MachineId_t>::max();
    for(unsigned machine_index = 0; machine_index < Machine_GetTotal(); machine_index++) {
        MachineId_t candidate = MachineId_t(machine_index);
        if(!IsMachineCompatibleForTask(candidate, task_id, 0))
            continue;
        MachineInfo_t candidate_info = Machine_GetInfo(candidate);
        unsigned candidate_perf = candidate_info.performance.empty() ? 0U : candidate_info.performance[0];
        if(candidate_perf != best_perf)
            continue;
        reserved_machine = min(reserved_machine, candidate);
    }
    return machine_id == reserved_machine;
}

uint64_t ScoreExistingVm(VMId_t vm_id, TaskId_t task_id, Priority_t priority) {
    VMInfo_t vm = VM_GetInfo(vm_id);
    MachineInfo_t machine = Machine_GetInfo(vm.machine_id);
    unsigned high_tasks = CountMachineTasksAtPriority(vm.machine_id, HIGH_PRIORITY);

    uint64_t queue_penalty = static_cast<uint64_t>(vm.active_tasks.size()) * 4000000ULL;
    uint64_t priority_penalty = static_cast<uint64_t>(CountTasksAtOrAbovePriority(vm, priority)) * 12000000ULL;
    uint64_t backlog_penalty = TotalRemainingInstructions(vm) / 1000ULL;
    uint64_t machine_load_penalty =
        static_cast<uint64_t>(machine.active_tasks) * 2000000ULL / max(1U, machine.num_cpus);
    uint64_t memory_penalty =
        static_cast<uint64_t>(machine.memory_used + GetTaskMemory(task_id)) * 1000ULL / max(1U, machine.memory_size);
    uint64_t reserved_penalty = 0;

    if(priority == HIGH_PRIORITY && IsReservedMidPriorityMachine(vm.machine_id, task_id))
        reserved_penalty += 100000000ULL;
    if(priority == MID_PRIORITY)
        reserved_penalty += static_cast<uint64_t>(high_tasks) * 25000000ULL;

    if(priority == HIGH_PRIORITY)
        return reserved_penalty + priority_penalty * 4ULL + backlog_penalty * 2ULL + queue_penalty * 4ULL +
               machine_load_penalty + memory_penalty;
    if(priority == MID_PRIORITY)
        return reserved_penalty + priority_penalty * 2ULL + backlog_penalty + queue_penalty * 2ULL +
               machine_load_penalty + memory_penalty;
    return queue_penalty + backlog_penalty + machine_load_penalty + memory_penalty;
}

uint64_t ScoreNewVmMachine(MachineId_t machine_id, TaskId_t task_id) {
    MachineInfo_t machine = Machine_GetInfo(machine_id);
    Priority_t priority = GetPriorityForTask(task_id);
    unsigned best_perf = BestCompatiblePerformance(task_id);
    unsigned machine_perf = machine.performance.empty() ? 0U : machine.performance[0];
    unsigned high_tasks = CountMachineTasksAtPriority(machine_id, HIGH_PRIORITY);

    uint64_t vm_penalty = static_cast<uint64_t>(machine.active_vms) * 300000ULL;
    uint64_t queue_penalty =
        static_cast<uint64_t>(machine.active_tasks) * 1000000ULL / max(1U, machine.num_cpus);
    uint64_t memory_penalty =
        static_cast<uint64_t>(machine.memory_used + GetTaskMemory(task_id) + VM_MEMORY_OVERHEAD) * 1000ULL /
        max(1U, machine.memory_size);
    uint64_t speed_bonus = static_cast<uint64_t>(machine.performance.empty() ? 0 : machine.performance[0]) * 100ULL;
    uint64_t gpu_bonus = IsTaskGPUCapable(task_id) && machine.gpus ? 500000ULL : 0ULL;
    uint64_t score =
        vm_penalty + queue_penalty + memory_penalty + 5000000ULL - min<uint64_t>(5000000ULL, speed_bonus + gpu_bonus);

    if(priority == HIGH_PRIORITY) {
        if(IsReservedMidPriorityMachine(machine_id, task_id))
            score += 100000000ULL;
        if(best_perf > machine_perf)
            score += static_cast<uint64_t>(best_perf - machine_perf) * 400000ULL;
    } else if(priority == MID_PRIORITY) {
        if(IsReservedMidPriorityMachine(machine_id, task_id))
            score = score > 3000000ULL ? score - 3000000ULL : 0ULL;
        score += static_cast<uint64_t>(high_tasks) * 25000000ULL;
    } else if(best_perf == machine_perf) {
        score += 2000000ULL;
    }

    return score;
}
}

void Scheduler::Init() {
    SimOutput("Scheduler::Init(): Total number of machines is " + to_string(Machine_GetTotal()), 3);
    SimOutput("Scheduler::Init(): Initializing scheduler", 1);

    task_to_vm.clear();
    vms.clear();
    machines.clear();
    machine_priority_counts.assign(Machine_GetTotal(), {0, 0, 0});

    active_machines = Machine_GetTotal();
    for(unsigned i = 0; i < active_machines; i++)
        machines.push_back(MachineId_t(i));

    SimOutput("Scheduler::Init(): Ready machines = " + to_string(machines.size()), 3);
}

void Scheduler::MigrationComplete(Time_t time, VMId_t vm_id) {
    SimOutput("Scheduler::MigrationComplete(): VM " + to_string(vm_id) + " finished migration at " +
              to_string(time), 3);
}

void Scheduler::NewTask(Time_t now, TaskId_t task_id) {
    Priority_t priority = GetPriorityForTask(task_id);
    SetTaskPriority(task_id, priority);

    if(migrating) {
        for(VMId_t vm_id : vms) {
            if(!IsVmCompatibleForTask(vm_id, task_id))
                continue;
            VM_AddTask(vm_id, task_id, priority);
            task_to_vm[task_id] = vm_id;
            machine_priority_counts[VM_GetInfo(vm_id).machine_id][priority]++;
            return;
        }
    }

    VMId_t best_vm = 0;
    uint64_t best_existing_vm_score = numeric_limits<uint64_t>::max();
    bool found_existing_vm = false;
    for(VMId_t vm_id : vms) {
        if(!IsVmCompatibleForTask(vm_id, task_id))
            continue;

        uint64_t score = ScoreExistingVm(vm_id, task_id, priority);
        if(score < best_existing_vm_score) {
            best_existing_vm_score = score;
            best_vm = vm_id;
            found_existing_vm = true;
        }
    }

    MachineId_t best_machine = 0;
    uint64_t best_new_vm_score = numeric_limits<uint64_t>::max();
    bool found_machine = false;
    for(MachineId_t machine_id : machines) {
        if(!IsMachineCompatibleForTask(machine_id, task_id, GetTaskMemory(task_id) + VM_MEMORY_OVERHEAD))
            continue;

        uint64_t score = ScoreNewVmMachine(machine_id, task_id);
        if(score < best_new_vm_score) {
            best_new_vm_score = score;
            best_machine = machine_id;
            found_machine = true;
        }
    }

    if(found_existing_vm && (!found_machine || best_existing_vm_score <= best_new_vm_score)) {
        VM_AddTask(best_vm, task_id, priority);
        task_to_vm[task_id] = best_vm;
        machine_priority_counts[VM_GetInfo(best_vm).machine_id][priority]++;
        SimOutput("Scheduler::NewTask(): Assigned task " + to_string(task_id) + " to existing VM " +
                  to_string(best_vm) + " with score " + to_string(best_existing_vm_score), 3);
        return;
    }

    if(!found_machine) {
        ThrowException("Scheduler::NewTask(): No compatible machine found for task ", task_id);
        return;
    }

    VMId_t new_vm = VM_Create(RequiredVMType(task_id), RequiredCPUType(task_id));
    VM_Attach(new_vm, best_machine);
    vms.push_back(new_vm);

    VM_AddTask(new_vm, task_id, priority);
    task_to_vm[task_id] = new_vm;
    machine_priority_counts[best_machine][priority]++;
    SimOutput("Scheduler::NewTask(): Created VM " + to_string(new_vm) + " on machine " +
              to_string(best_machine) + " for task " + to_string(task_id) + " at time " + to_string(now), 2);
}

void Scheduler::PeriodicCheck(Time_t now) {
    // Reserved for future adjustments such as energy-aware consolidation.
    (void) now;
}

void Scheduler::Shutdown(Time_t time) {
    for(VMId_t vm_id : vms) {
        if(!VM_GetInfo(vm_id).active_tasks.empty())
            continue;
        VM_Shutdown(vm_id);
    }
    SimOutput("SimulationComplete(): Finished!", 4);
    SimOutput("SimulationComplete(): Time is " + to_string(time), 4);
}

void Scheduler::TaskComplete(Time_t now, TaskId_t task_id) {
    auto vm_it = task_to_vm.find(task_id);
    if(vm_it != task_to_vm.end()) {
        VMId_t vm_id = vm_it->second;
        MachineId_t machine_id = VM_GetInfo(vm_id).machine_id;
        Priority_t priority = static_cast<Priority_t>(GetTaskPriority(task_id));
        task_to_vm.erase(vm_it);
        if(machine_id < machine_priority_counts.size() && machine_priority_counts[machine_id][priority] > 0)
            machine_priority_counts[machine_id][priority]--;

        if(VM_GetInfo(vm_id).active_tasks.empty()) {
            VM_Shutdown(vm_id);
            vms.erase(remove(vms.begin(), vms.end(), vm_id), vms.end());
        }
    }
    SimOutput("Scheduler::TaskComplete(): Task " + to_string(task_id) + " is complete at " + to_string(now), 4);
}

// Public interface below

static Scheduler Scheduler;

void InitScheduler() {
    SimOutput("InitScheduler(): Initializing scheduler", 4);
    Scheduler.Init();
}

void HandleNewTask(Time_t time, TaskId_t task_id) {
    SimOutput("HandleNewTask(): Received new task " + to_string(task_id) + " at time " + to_string(time), 4);
    Scheduler.NewTask(time, task_id);
}

void HandleTaskCompletion(Time_t time, TaskId_t task_id) {
    SimOutput("HandleTaskCompletion(): Task " + to_string(task_id) + " completed at time " + to_string(time), 4);
    Scheduler.TaskComplete(time, task_id);
}

void MemoryWarning(Time_t time, MachineId_t machine_id) {
    SimOutput("MemoryWarning(): Overflow at " + to_string(machine_id) + " was detected at time " + to_string(time), 0);
}

void MigrationDone(Time_t time, VMId_t vm_id) {
    SimOutput("MigrationDone(): Migration of VM " + to_string(vm_id) + " was completed at time " + to_string(time), 4);
    Scheduler.MigrationComplete(time, vm_id);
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

void SLAWarning(Time_t time, TaskId_t task_id) {
    SimOutput("SLAWarning(): Task " + to_string(task_id) + " violated SLA at time " + to_string(time), 1);
}

void StateChangeComplete(Time_t time, MachineId_t machine_id) {
    SimOutput("StateChangeComplete(): Machine " + to_string(machine_id) + " finished state change at " +
              to_string(time), 4);
}
