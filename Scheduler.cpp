//
//  Scheduler.cpp
//  CloudSim
//
//  Created by ELMOOTAZBELLAH ELNOZAHY on 10/20/24.
//

#include "Scheduler.hpp"

#include <algorithm>
#include <limits>
#include <unordered_map>

static unsigned activeMachines = 16;

namespace {
unordered_map<TaskId_t, VMId_t> taskToVm;

// Assign priority for each SLA level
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

// Check if machine works, get first machine
bool machineFits(MachineId_t machineId, TaskId_t taskId, unsigned extraMem) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    if(machine.cpu != RequiredCPUType(taskId))
        return false;
    if(IsTaskGPUCapable(taskId) && !machine.gpus)
        return false;
    return machine.memory_used + extraMem <= machine.memory_size;
}

// Check if a VM can host us
bool vmFits(VMId_t vmId, TaskId_t taskId) {
    VMInfo_t vm = VM_GetInfo(vmId);
    if(vm.cpu != RequiredCPUType(taskId))
        return false;
    if(vm.vm_type != RequiredVMType(taskId))
        return false;
    return machineFits(vm.machine_id, taskId, GetTaskMemory(taskId));
}

// Try to keep queues shorter for higher priority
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

// Check VM space
bool vmHasRoom(VMId_t vmId, Priority_t prio) {
    return VM_GetInfo(vmId).active_tasks.size() < vmLimit(prio);
}

// Assign machine threshold per machine
bool machineHasRoom(MachineId_t machineId, Priority_t prio) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    switch(prio) {
        case HIGH_PRIORITY:
            return machine.active_tasks < machine.num_cpus * 2U;
        case MID_PRIORITY:
            return machine.active_tasks < machine.num_cpus * 2U;
        case LOW_PRIORITY:
        default:
            return machine.active_tasks < machine.num_cpus * 3U;
    }
}

// Num active tasks constitutes machine load
unsigned machineLoad(MachineId_t machineId) {
    MachineInfo_t machine = Machine_GetInfo(machineId);
    return machine.active_tasks;
}

// Try getting the first open machine, sort by least busy afterwards
MachineId_t pickMachine(const vector<MachineId_t> & machines, TaskId_t taskId, Priority_t prio) {
    MachineId_t firstOpen = numeric_limits<MachineId_t>::max();
    MachineId_t leastBusy = numeric_limits<MachineId_t>::max();
    unsigned leastLoad = numeric_limits<unsigned>::max();
    unsigned fewestVms = numeric_limits<unsigned>::max();

    for(MachineId_t machineId : machines) {
        if(!machineFits(machineId, taskId, GetTaskMemory(taskId) + VM_MEMORY_OVERHEAD))
            continue;

        if(firstOpen == numeric_limits<MachineId_t>::max() && machineHasRoom(machineId, prio)) {
            firstOpen = machineId;
        }

        MachineInfo_t machine = Machine_GetInfo(machineId);
        unsigned load = machineLoad(machineId);
        if(leastBusy == numeric_limits<MachineId_t>::max() || load < leastLoad ||
           (load == leastLoad && machine.active_vms < fewestVms)) {
            leastBusy = machineId;
            leastLoad = load;
            fewestVms = machine.active_vms;
        }
    }

    if(firstOpen != numeric_limits<MachineId_t>::max())
        return firstOpen;
    return leastBusy;
}

// Choose which VM to host current task
VMId_t pickVm(const vector<VMId_t> & vms, MachineId_t machineId, TaskId_t taskId, Priority_t prio) {
    VMId_t bestVm = numeric_limits<VMId_t>::max();
    size_t bestQ = numeric_limits<size_t>::max();

    for(VMId_t vmId : vms) {
        if(!vmFits(vmId, taskId))
            continue;
        if(VM_GetInfo(vmId).machine_id != machineId)
            continue;
        if(!vmHasRoom(vmId, prio))
            continue;

        size_t q = VM_GetInfo(vmId).active_tasks.size();
        if(bestVm == numeric_limits<VMId_t>::max() || q < bestQ) {
            bestVm = vmId;
            bestQ = q;
        }
    }

    return bestVm;
}
}

void Scheduler::Init() {
    SimOutput("Scheduler::Init(): Total number of machines is " + to_string(Machine_GetTotal()), 3);
    SimOutput("Scheduler::Init(): Initializing scheduler", 1);

    taskToVm.clear();
    vms.clear();
    machines.clear();

    activeMachines = Machine_GetTotal();
    for(unsigned i = 0; i < activeMachines; i++)
        machines.push_back(MachineId_t(i));

    SimOutput("Scheduler::Init(): Ready machines = " + to_string(machines.size()), 3);
}

void Scheduler::MigrationComplete(Time_t time, VMId_t vmId) {
    SimOutput("Scheduler::MigrationComplete(): VM " + to_string(vmId) + " finished migration at " +
              to_string(time), 3);
}

void Scheduler::NewTask(Time_t now, TaskId_t taskId) {
    Priority_t prio = getPrio(taskId);
    SetTaskPriority(taskId, prio);

    // Machine order picked in the most greedy way
    MachineId_t machineId = pickMachine(machines, taskId, prio);
    if(machineId == numeric_limits<MachineId_t>::max()) {
        ThrowException("Scheduler::NewTask(): No compatible machine found for task ", taskId);
        return;
    }

    // Share VM if possible
    VMId_t vmId = pickVm(vms, machineId, taskId, prio);
    if(vmId != numeric_limits<VMId_t>::max()) {
        VM_AddTask(vmId, taskId, prio);
        taskToVm[taskId] = vmId;
        SimOutput("Scheduler::NewTask(): Assigned task " + to_string(taskId) + " to machine " +
                  to_string(machineId) + " using VM " + to_string(vmId), 2);
        return;
    }

    // Open new VM if we can't share
    VMId_t newVm = VM_Create(RequiredVMType(taskId), RequiredCPUType(taskId));
    VM_Attach(newVm, machineId);
    vms.push_back(newVm);

    VM_AddTask(newVm, taskId, prio);
    taskToVm[taskId] = newVm;
    SimOutput("Scheduler::NewTask(): Created VM " + to_string(newVm) + " on machine " +
              to_string(machineId) + " for task " + to_string(taskId) + " at time " + to_string(now), 2);
}

void Scheduler::PeriodicCheck(Time_t now) {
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

void Scheduler::TaskComplete(Time_t now, TaskId_t taskId) {
    auto it = taskToVm.find(taskId);
    if(it != taskToVm.end()) {
        VMId_t vmId = it->second;
        taskToVm.erase(it);

        if(VM_GetInfo(vmId).active_tasks.empty()) {
            VM_Shutdown(vmId);
            vms.erase(remove(vms.begin(), vms.end(), vmId), vms.end());
        }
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
