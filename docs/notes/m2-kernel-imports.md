# M2 kernel imports of Unreal Championship 2

The 156 kernel exports the retail XBE imports (ordinals and names from its
kernel thunk table, through the uc2fs FFI), with the number of kernel call
sites in a lift of the reference disc and the M2 task that implements each
one. The assignment is binding for Tasks 4 to 7.

- Ordinal and name: `runtime/src/kernel/exports.inc` (the 5838 retail kernel).
- Kind: `fn` is a function export (calling convention and argument count in
  `exports.inc`); `data` is a data export, whose thunk slot holds the guest
  address of a runtime-owned object (`UC2_KDATA`; Task 3 allocates it
  zero-filled).
- Direct: `uc2_kernel_call(ctx, <ord>)` occurrences in the lifted C, i.e.
  `call [slot]` and `jmp [slot]` sites.
- All sites: `kernel_call_sites` in the lift's `report.json`: the direct ones
  plus `mov reg,[slot]; call reg` sites (these reach the handler through
  `uc2_call_indirect`) and calls to `jmp [slot]` import stubs. A row with 0
  sites is still imported (data exports are never called) and still needs its
  handler or initializer.
- Totals: 156 imports, 1147 direct sites in 129 ordinals, 1337 sites in all.
- Reproduce: `UC2_ISO=... UC2_PRINT_IMPORTS=1 test_dispatch "[iso]"` prints the
  imports; the `kernel_call_sites` test checks the table's argument counts
  against these sites.

Task split by family: **4** threads, IRQL, time, `KeTickCount`; **5** dispatcher
objects, waits, DPCs and timers, handles, critical sections; **6** files, I/O
and symbolic links; **7** everything else (Mm, Ex, Rtl, Hal, Av, Xc, Ob, Dbg,
Ps objects, and the data exports other than `KeTickCount`).
`ObReferenceObjectByHandle` is in Task 5 because it resolves handles in
Task 5's handle table. `IoFileObjectType` (a data export) is in Task 6 with
the file objects. Task 5 also registers the `UC2_KDATA` initializers of the
two type objects `ObReferenceObjectByHandle` compares against,
`ExEventObjectType` and `PsThreadObjectType` (listed under Task 7 below).


## Task 4: threads, IRQL, time (17 imports, 368 sites)

| Ordinal | Name | Kind | Direct | All sites |
|---:|---|---|---:|---:|
| 99 | `KeDelayExecutionThread` | fn | 3 | 3 |
| 126 | `KeQueryPerformanceCounter` | fn | 1 | 1 |
| 127 | `KeQueryPerformanceFrequency` | fn | 1 | 1 |
| 128 | `KeQuerySystemTime` | fn | 24 | 39 |
| 129 | `KeRaiseIrqlToDpcLevel` | fn | 117 | 118 |
| 139 | `KeRestoreFloatingPointState` | fn | 9 | 9 |
| 142 | `KeSaveFloatingPointState` | fn | 10 | 10 |
| 143 | `KeSetBasePriorityThread` | fn | 1 | 1 |
| 151 | `KeStallExecutionProcessor` | fn | 9 | 11 |
| 156 | `KeTickCount` | data | 0 | 0 |
| 160 | `KfRaiseIrql` | fn | 3 | 3 |
| 161 | `KfLowerIrql` | fn | 169 | 166 |
| 224 | `NtResumeThread` | fn | 1 | 1 |
| 228 | `NtSetSystemTime` | fn | 1 | 1 |
| 231 | `NtSuspendThread` | fn | 1 | 1 |
| 255 | `PsCreateSystemThreadEx` | fn | 1 | 1 |
| 258 | `PsTerminateSystemThread` | fn | 2 | 2 |

## Task 5: dispatcher objects, waits, DPCs, handles, critical sections (31 imports, 458 sites)

| Ordinal | Name | Kind | Direct | All sites |
|---:|---|---|---:|---:|
| 97 | `KeCancelTimer` | fn | 14 | 14 |
| 98 | `KeConnectInterrupt` | fn | 5 | 5 |
| 100 | `KeDisconnectInterrupt` | fn | 4 | 4 |
| 107 | `KeInitializeDpc` | fn | 14 | 15 |
| 109 | `KeInitializeInterrupt` | fn | 5 | 5 |
| 113 | `KeInitializeTimerEx` | fn | 9 | 9 |
| 119 | `KeInsertQueueDpc` | fn | 7 | 7 |
| 137 | `KeRemoveQueueDpc` | fn | 5 | 5 |
| 145 | `KeSetEvent` | fn | 26 | 26 |
| 149 | `KeSetTimer` | fn | 15 | 15 |
| 150 | `KeSetTimerEx` | fn | 1 | 1 |
| 153 | `KeSynchronizeExecution` | fn | 1 | 1 |
| 158 | `KeWaitForMultipleObjects` | fn | 1 | 1 |
| 159 | `KeWaitForSingleObject` | fn | 7 | 8 |
| 186 | `NtClearEvent` | fn | 1 | 1 |
| 187 | `NtClose` | fn | 33 | 34 |
| 189 | `NtCreateEvent` | fn | 1 | 1 |
| 192 | `NtCreateMutant` | fn | 1 | 1 |
| 193 | `NtCreateSemaphore` | fn | 1 | 1 |
| 197 | `NtDuplicateObject` | fn | 1 | 1 |
| 205 | `NtPulseEvent` | fn | 1 | 1 |
| 221 | `NtReleaseMutant` | fn | 1 | 1 |
| 222 | `NtReleaseSemaphore` | fn | 1 | 1 |
| 225 | `NtSetEvent` | fn | 4 | 4 |
| 233 | `NtWaitForSingleObject` | fn | 2 | 2 |
| 234 | `NtWaitForSingleObjectEx` | fn | 1 | 1 |
| 235 | `NtWaitForMultipleObjectsEx` | fn | 1 | 1 |
| 246 | `ObReferenceObjectByHandle` | fn | 9 | 9 |
| 277 | `RtlEnterCriticalSection` | fn | 14 | 15 |
| 291 | `RtlInitializeCriticalSection` | fn | 7 | 7 |
| 294 | `RtlLeaveCriticalSection` | fn | 261 | 261 |

## Task 6: files, I/O, symbolic links (29 imports, 101 sites)

| Ordinal | Name | Kind | Direct | All sites |
|---:|---|---|---:|---:|
| 37 | `FscSetCacheSize` | fn | 1 | 1 |
| 62 | `IoBuildSynchronousFsdRequest` | fn | 1 | 1 |
| 65 | `IoCreateDevice` | fn | 0 | 0 |
| 67 | `IoCreateSymbolicLink` | fn | 5 | 5 |
| 69 | `IoDeleteSymbolicLink` | fn | 2 | 2 |
| 71 | `IoFileObjectType` | data | 0 | 0 |
| 74 | `IoInvalidDeviceRequest` | fn | 0 | 0 |
| 81 | `IoStartNextPacket` | fn | 0 | 0 |
| 83 | `IoStartPacket` | fn | 0 | 0 |
| 84 | `IoSynchronousDeviceIoControlRequest` | fn | 0 | 1 |
| 85 | `IoSynchronousFsdRequest` | fn | 1 | 1 |
| 86 | `IofCallDriver` | fn | 1 | 1 |
| 87 | `IofCompleteRequest` | fn | 1 | 1 |
| 190 | `NtCreateFile` | fn | 10 | 10 |
| 195 | `NtDeleteFile` | fn | 1 | 1 |
| 196 | `NtDeviceIoControlFile` | fn | 0 | 1 |
| 198 | `NtFlushBuffersFile` | fn | 1 | 1 |
| 200 | `NtFsControlFile` | fn | 1 | 1 |
| 202 | `NtOpenFile` | fn | 14 | 14 |
| 203 | `NtOpenSymbolicLinkObject` | fn | 3 | 3 |
| 207 | `NtQueryDirectoryFile` | fn | 3 | 3 |
| 210 | `NtQueryFullAttributesFile` | fn | 2 | 2 |
| 211 | `NtQueryInformationFile` | fn | 9 | 9 |
| 215 | `NtQuerySymbolicLinkObject` | fn | 3 | 3 |
| 218 | `NtQueryVolumeInformationFile` | fn | 3 | 3 |
| 219 | `NtReadFile` | fn | 7 | 8 |
| 226 | `NtSetInformationFile` | fn | 15 | 17 |
| 236 | `NtWriteFile` | fn | 12 | 12 |
| 359 | `IoMarkIrpMustComplete` | fn | 0 | 0 |

## Task 7: everything else (79 imports, 410 sites)

| Ordinal | Name | Kind | Direct | All sites |
|---:|---|---|---:|---:|
| 1 | `AvGetSavedDataAddress` | fn | 4 | 4 |
| 2 | `AvSendTVEncoderOption` | fn | 6 | 6 |
| 3 | `AvSetDisplayMode` | fn | 1 | 1 |
| 4 | `AvSetSavedDataAddress` | fn | 3 | 3 |
| 8 | `DbgPrint` | fn | 1 | 1 |
| 15 | `ExAllocatePoolWithTag` | fn | 11 | 13 |
| 16 | `ExEventObjectType` | data | 0 | 0 |
| 17 | `ExFreePool` | fn | 10 | 9 |
| 23 | `ExQueryPoolBlockSize` | fn | 2 | 2 |
| 24 | `ExQueryNonVolatileSetting` | fn | 1 | 12 |
| 40 | `HalDiskCachePartitionCount` | data | 0 | 0 |
| 41 | `HalDiskModelNumber` | data | 0 | 0 |
| 42 | `HalDiskSerialNumber` | data | 0 | 0 |
| 44 | `HalGetInterruptVector` | fn | 5 | 5 |
| 46 | `HalReadWritePCISpace` | fn | 0 | 1 |
| 47 | `HalRegisterShutdownNotification` | fn | 10 | 11 |
| 49 | `HalReturnToFirmware` | fn | 4 | 4 |
| 95 | `KeBugCheck` | fn | 2 | 2 |
| 164 | `LaunchDataPage` | data | 0 | 0 |
| 165 | `MmAllocateContiguousMemory` | fn | 2 | 2 |
| 166 | `MmAllocateContiguousMemoryEx` | fn | 5 | 5 |
| 167 | `MmAllocateSystemMemory` | fn | 1 | 1 |
| 168 | `MmClaimGpuInstanceMemory` | fn | 1 | 1 |
| 169 | `MmCreateKernelStack` | fn | 1 | 1 |
| 170 | `MmDeleteKernelStack` | fn | 2 | 2 |
| 171 | `MmFreeContiguousMemory` | fn | 7 | 7 |
| 172 | `MmFreeSystemMemory` | fn | 3 | 3 |
| 173 | `MmGetPhysicalAddress` | fn | 13 | 13 |
| 175 | `MmLockUnlockBufferPages` | fn | 12 | 13 |
| 176 | `MmLockUnlockPhysicalPage` | fn | 2 | 3 |
| 178 | `MmPersistContiguousMemory` | fn | 3 | 3 |
| 179 | `MmQueryAddressProtect` | fn | 1 | 1 |
| 180 | `MmQueryAllocationSize` | fn | 4 | 4 |
| 181 | `MmQueryStatistics` | fn | 2 | 2 |
| 182 | `MmSetAddressProtect` | fn | 1 | 1 |
| 184 | `NtAllocateVirtualMemory` | fn | 9 | 11 |
| 199 | `NtFreeVirtualMemory` | fn | 11 | 11 |
| 217 | `NtQueryVirtualMemory` | fn | 1 | 3 |
| 247 | `ObReferenceObjectByName` | fn | 1 | 1 |
| 250 | `ObfDereferenceObject` | fn | 16 | 15 |
| 252 | `PhyGetLinkState` | fn | 3 | 3 |
| 253 | `PhyInitialize` | fn | 2 | 2 |
| 259 | `PsThreadObjectType` | data | 0 | 0 |
| 260 | `RtlAnsiStringToUnicodeString` | fn | 1 | 1 |
| 269 | `RtlCompareMemoryUlong` | fn | 7 | 7 |
| 270 | `RtlCompareString` | fn | 1 | 1 |
| 279 | `RtlEqualString` | fn | 1 | 1 |
| 289 | `RtlInitAnsiString` | fn | 19 | 24 |
| 301 | `RtlNtStatusToDosError` | fn | 25 | 29 |
| 302 | `RtlRaiseException` | fn | 4 | 4 |
| 304 | `RtlTimeFieldsToTime` | fn | 2 | 3 |
| 305 | `RtlTimeToTimeFields` | fn | 5 | 5 |
| 308 | `RtlUnicodeStringToAnsiString` | fn | 1 | 1 |
| 312 | `RtlUnwind` | fn | 1 | 1 |
| 322 | `XboxHardwareInfo` | data | 0 | 0 |
| 323 | `XboxHDKey` | data | 0 | 0 |
| 324 | `XboxKrnlVersion` | data | 0 | 0 |
| 325 | `XboxSignatureKey` | data | 0 | 0 |
| 326 | `XeImageFileName` | data | 0 | 0 |
| 327 | `XeLoadSection` | fn | 1 | 1 |
| 328 | `XeUnloadSection` | fn | 1 | 1 |
| 335 | `XcSHAInit` | fn | 1 | 19 |
| 336 | `XcSHAUpdate` | fn | 1 | 26 |
| 337 | `XcSHAFinal` | fn | 1 | 19 |
| 338 | `XcRC4Key` | fn | 1 | 4 |
| 339 | `XcRC4Crypt` | fn | 1 | 7 |
| 340 | `XcHMAC` | fn | 1 | 40 |
| 344 | `XcVerifyPKCS1Signature` | fn | 1 | 1 |
| 345 | `XcModExp` | fn | 1 | 3 |
| 346 | `XcDESKeyParity` | fn | 1 | 13 |
| 347 | `XcKeyTable` | fn | 1 | 8 |
| 349 | `XcBlockCryptCBC` | fn | 1 | 8 |
| 353 | `XboxLANKey` | data | 0 | 0 |
| 354 | `XboxAlternateSignatureKeys` | data | 0 | 0 |
| 355 | `XePublicKeyData` | data | 0 | 0 |
| 356 | `HalBootSMCVideoMode` | data | 0 | 0 |
| 357 | `IdexChannelObject` | data | 0 | 0 |
| 358 | `HalIsResetOrShutdownPending` | fn | 0 | 0 |
| 360 | `HalInitiateShutdown` | fn | 1 | 1 |
