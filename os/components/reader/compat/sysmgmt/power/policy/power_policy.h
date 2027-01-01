#pragma once
// Reader-port stand-in for the vendor power policy. The stock reader only
// uses PowerCpuWorkHold to keep the CPU awake during background work; mOS has
// its own power policy and the reader keeps the device awake through the
// shell while a book is open.
class PowerCpuWorkHold {
public:
    PowerCpuWorkHold() = default;
    ~PowerCpuWorkHold() = default;
    PowerCpuWorkHold(const PowerCpuWorkHold&) = delete;
    PowerCpuWorkHold& operator=(const PowerCpuWorkHold&) = delete;
};
