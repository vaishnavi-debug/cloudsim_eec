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

unsigned VmQueueLimit(Priority_t priority) {
    switch(priority) {
        case HIGH_PRIORITY:
            return 1;
        case MID_PRIORITY:
            return 2;
        case LOW_PRIORITY:
        default:
            return 4;
    }
}

bool VmHasQueueRoom(VMId_t vm_id, Priority_t priority) {
    return VM_GetInfo(vm_id).active_tasks.size() < VmQueueLimit(priority);
}

bool MachineHasHeadroom(MachineId_t machine_id, Priority_t priority) {
    MachineInfo_t machine = Machine_GetInfo(machine_id);
    switch(priority) {
        case HIGH_PRIORITY:
            return machine.active_tasks < machine.num_cpus * 2U;
        case MID_PRIORITY:
            return machine.active_tasks < machine.num_cpus * 2U;
        case LOW_PRIORITY:
        default:
            return machine.active_tasks < machine.num_cpus * 3U;
    }
}

unsigned MachineWorkload(MachineId_t machine_id) {
    MachineInfo_t machine = Machine_GetInfo(machine_id);
    return machine.active_tasks;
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

    MachineId_t selected_machine = numeric_limits<MachineId_t>::max();
    MachineId_t fallback_machine = numeric_limits<MachineId_t>::max();
    unsigned fallback_workload = numeric_limits<unsigned>::max();
    unsigned fallback_vms = numeric_limits<unsigned>::max();
    for(MachineId_t machine_id : machines) {
        if(!IsMachineCompatibleForTask(machine_id, task_id, GetTaskMemory(task_id) + VM_MEMORY_OVERHEAD))
            continue;
        if(selected_machine == numeric_limits<MachineId_t>::max() && MachineHasHeadroom(machine_id, priority))
            selected_machine = machine_id;

        MachineInfo_t machine = Machine_GetInfo(machine_id);
        unsigned workload = MachineWorkload(machine_id);
        if(fallback_machine == numeric_limits<MachineId_t>::max() || workload < fallback_workload ||
           (workload == fallback_workload && machine.active_vms < fallback_vms)) {
            fallback_machine = machine_id;
            fallback_workload = workload;
            fallback_vms = machine.active_vms;
        }
    }

    if(selected_machine == numeric_limits<MachineId_t>::max())
        selected_machine = fallback_machine;

    if(selected_machine == numeric_limits<MachineId_t>::max()) {
        ThrowException("Scheduler::NewTask(): No compatible machine found for task ", task_id);
        return;
    }

    VMId_t selected_vm = numeric_limits<VMId_t>::max();
    size_t best_queue = numeric_limits<size_t>::max();
    for(VMId_t vm_id : vms) {
        if(!IsVmCompatibleForTask(vm_id, task_id))
            continue;
        if(VM_GetInfo(vm_id).machine_id != selected_machine)
            continue;
        if(!VmHasQueueRoom(vm_id, priority))
            continue;

        size_t queue_size = VM_GetInfo(vm_id).active_tasks.size();
        if(selected_vm == numeric_limits<VMId_t>::max() || queue_size < best_queue) {
            selected_vm = vm_id;
            best_queue = queue_size;
        }
    }

    if(selected_vm != numeric_limits<VMId_t>::max()) {
        VM_AddTask(selected_vm, task_id, priority);
        task_to_vm[task_id] = selected_vm;
        machine_priority_counts[selected_machine][priority]++;
        SimOutput("Scheduler::NewTask(): Assigned task " + to_string(task_id) + " to machine " +
                  to_string(selected_machine) + " using VM " + to_string(selected_vm), 2);
        return;
    }

    VMId_t new_vm = VM_Create(RequiredVMType(task_id), RequiredCPUType(task_id));
    VM_Attach(new_vm, selected_machine);
    vms.push_back(new_vm);

    VM_AddTask(new_vm, task_id, priority);
    task_to_vm[task_id] = new_vm;
    machine_priority_counts[selected_machine][priority]++;
    SimOutput("Scheduler::NewTask(): Created VM " + to_string(new_vm) + " on machine " +
              to_string(selected_machine) + " for task " + to_string(task_id) + " at time " + to_string(now), 2);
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
