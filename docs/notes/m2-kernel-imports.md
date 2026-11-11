# M2 kernel imports of Unreal Championship 2

The 156 kernel exports the retail XBE imports (ordinals and names from its
kernel thunk table, through the uc2fs FFI), with the number of direct kernel
call sites in a lift of the reference disc and the M2 task that implements
each one. The assignment is binding for Tasks 4 to 7.

- Ordinal and name: `runtime/src/kernel/exports.inc`.
- Kind: `fn` is a function export (with its calling convention in `exports.inc`);
  `data` is a data export, whose thunk slot holds the guest address of a
  runtime-owned object (`UC2_KDATA`, Task 3 allocates it zero-filled).
- Sites: `uc2_kernel_call(ctx, <ord>)` occurrences from
  `xrecomp lift "$UC2_ISO"`. They are direct calls only: about 130 further sites
  load a thunk slot and call it indirectly, which reaches the same handler
  through `uc2_call_indirect`, so a row with 0 sites is still imported and still
  needs its handler (data exports are never called).
- Totals: 156 imports, 1147 direct kernel call sites in 129 distinct ordinals.
- Reproduce: `UC2_ISO=... UC2_PRINT_IMPORTS=1 build/runtime/test_dispatch "[iso]"`
  prints the imports, and the sites are counted in the lifted C.

Task split by family: **4** threads, IRQL, time, `KeTickCount`; **5** dispatcher
objects, waits, DPCs and timers, handles, critical sections; **6** files, I/O
and symbolic links; **7** everything else (Mm, Ex, Rtl, Hal, Av, Xc, Ob, Dbg,
Ps objects, and the data exports other than `KeTickCount`).


## Task 4: threads, IRQL, time (17 imports, 353 sites)

| Ordinal | Name | Kind | Sites |
|---:|---|---|---:|
| 99 | `KeDelayExecutionThread` | fn | 3 |
| 126 | `KeQueryPerformanceCounter` | fn | 1 |
| 127 | `KeQueryPerformanceFrequency` | fn | 1 |
| 128 | `KeQuerySystemTime` | fn | 24 |
| 129 | `KeRaiseIrqlToDpcLevel` | fn | 117 |
| 139 | `KeRestoreFloatingPointState` | fn | 9 |
| 142 | `KeSaveFloatingPointState` | fn | 10 |
| 143 | `KeSetBasePriorityThread` | fn | 1 |
| 151 | `KeStallExecutionProcessor` | fn | 9 |
| 156 | `KeTickCount` | data | 0 |
| 160 | `KfRaiseIrql` | fn | 3 |
| 161 | `KfLowerIrql` | fn | 169 |
| 224 | `NtResumeThread` | fn | 1 |
| 228 | `NtSetSystemTime` | fn | 1 |
| 231 | `NtSuspendThread` | fn | 1 |
| 255 | `PsCreateSystemThreadEx` | fn | 1 |
| 258 | `PsTerminateSystemThread` | fn | 2 |

## Task 5: dispatcher objects, waits, DPCs, handles, critical sections (30 imports, 445 sites)

| Ordinal | Name | Kind | Sites |
|---:|---|---|---:|
| 97 | `KeCancelTimer` | fn | 14 |
| 98 | `KeConnectInterrupt` | fn | 5 |
| 100 | `KeDisconnectInterrupt` | fn | 4 |
| 107 | `KeInitializeDpc` | fn | 14 |
| 109 | `KeInitializeInterrupt` | fn | 5 |
| 113 | `KeInitializeTimerEx` | fn | 9 |
| 119 | `KeInsertQueueDpc` | fn | 7 |
| 137 | `KeRemoveQueueDpc` | fn | 5 |
| 145 | `KeSetEvent` | fn | 26 |
| 149 | `KeSetTimer` | fn | 15 |
| 150 | `KeSetTimerEx` | fn | 1 |
| 153 | `KeSynchronizeExecution` | fn | 1 |
| 158 | `KeWaitForMultipleObjects` | fn | 1 |
| 159 | `KeWaitForSingleObject` | fn | 7 |
| 186 | `NtClearEvent` | fn | 1 |
| 187 | `NtClose` | fn | 33 |
| 189 | `NtCreateEvent` | fn | 1 |
| 192 | `NtCreateMutant` | fn | 1 |
| 193 | `NtCreateSemaphore` | fn | 1 |
| 197 | `NtDuplicateObject` | fn | 1 |
| 205 | `NtPulseEvent` | fn | 1 |
| 221 | `NtReleaseMutant` | fn | 1 |
| 222 | `NtReleaseSemaphore` | fn | 1 |
| 225 | `NtSetEvent` | fn | 4 |
| 233 | `NtWaitForSingleObject` | fn | 2 |
| 234 | `NtWaitForSingleObjectEx` | fn | 1 |
| 235 | `NtWaitForMultipleObjectsEx` | fn | 1 |
| 277 | `RtlEnterCriticalSection` | fn | 14 |
| 291 | `RtlInitializeCriticalSection` | fn | 7 |
| 294 | `RtlLeaveCriticalSection` | fn | 261 |

## Task 6: files, I/O, symbolic links (29 imports, 96 sites)

| Ordinal | Name | Kind | Sites |
|---:|---|---|---:|
| 37 | `FscSetCacheSize` | fn | 1 |
| 62 | `IoBuildSynchronousFsdRequest` | fn | 1 |
| 65 | `IoCreateDevice` | fn | 0 |
| 67 | `IoCreateSymbolicLink` | fn | 5 |
| 69 | `IoDeleteSymbolicLink` | fn | 2 |
| 71 | `IoFileObjectType` | data | 0 |
| 74 | `IoInvalidDeviceRequest` | fn | 0 |
| 81 | `IoStartNextPacket` | fn | 0 |
| 83 | `IoStartPacket` | fn | 0 |
| 84 | `IoSynchronousDeviceIoControlRequest` | fn | 0 |
| 85 | `IoSynchronousFsdRequest` | fn | 1 |
| 86 | `IofCallDriver` | fn | 1 |
| 87 | `IofCompleteRequest` | fn | 1 |
| 190 | `NtCreateFile` | fn | 10 |
| 195 | `NtDeleteFile` | fn | 1 |
| 196 | `NtDeviceIoControlFile` | fn | 0 |
| 198 | `NtFlushBuffersFile` | fn | 1 |
| 200 | `NtFsControlFile` | fn | 1 |
| 202 | `NtOpenFile` | fn | 14 |
| 203 | `NtOpenSymbolicLinkObject` | fn | 3 |
| 207 | `NtQueryDirectoryFile` | fn | 3 |
| 210 | `NtQueryFullAttributesFile` | fn | 2 |
| 211 | `NtQueryInformationFile` | fn | 9 |
| 215 | `NtQuerySymbolicLinkObject` | fn | 3 |
| 218 | `NtQueryVolumeInformationFile` | fn | 3 |
| 219 | `NtReadFile` | fn | 7 |
| 226 | `NtSetInformationFile` | fn | 15 |
| 236 | `NtWriteFile` | fn | 12 |
| 359 | `IoMarkIrpMustComplete` | fn | 0 |

## Task 7: everything else (80 imports, 253 sites)

| Ordinal | Name | Kind | Sites |
|---:|---|---|---:|
| 1 | `AvGetSavedDataAddress` | fn | 4 |
| 2 | `AvSendTVEncoderOption` | fn | 6 |
| 3 | `AvSetDisplayMode` | fn | 1 |
| 4 | `AvSetSavedDataAddress` | fn | 3 |
| 8 | `DbgPrint` | fn | 1 |
| 15 | `ExAllocatePoolWithTag` | fn | 11 |
| 16 | `ExEventObjectType` | data | 0 |
| 17 | `ExFreePool` | fn | 10 |
| 23 | `ExQueryPoolBlockSize` | fn | 2 |
| 24 | `ExQueryNonVolatileSetting` | fn | 1 |
| 40 | `HalDiskCachePartitionCount` | data | 0 |
| 41 | `HalDiskModelNumber` | data | 0 |
| 42 | `HalDiskSerialNumber` | data | 0 |
| 44 | `HalGetInterruptVector` | fn | 5 |
| 46 | `HalReadWritePCISpace` | fn | 0 |
| 47 | `HalRegisterShutdownNotification` | fn | 10 |
| 49 | `HalReturnToFirmware` | fn | 4 |
| 95 | `KeBugCheck` | fn | 2 |
| 164 | `LaunchDataPage` | data | 0 |
| 165 | `MmAllocateContiguousMemory` | fn | 2 |
| 166 | `MmAllocateContiguousMemoryEx` | fn | 5 |
| 167 | `MmAllocateSystemMemory` | fn | 1 |
| 168 | `MmClaimGpuInstanceMemory` | fn | 1 |
| 169 | `MmCreateKernelStack` | fn | 1 |
| 170 | `MmDeleteKernelStack` | fn | 2 |
| 171 | `MmFreeContiguousMemory` | fn | 7 |
| 172 | `MmFreeSystemMemory` | fn | 3 |
| 173 | `MmGetPhysicalAddress` | fn | 13 |
| 175 | `MmLockUnlockBufferPages` | fn | 12 |
| 176 | `MmLockUnlockPhysicalPage` | fn | 2 |
| 178 | `MmPersistContiguousMemory` | fn | 3 |
| 179 | `MmQueryAddressProtect` | fn | 1 |
| 180 | `MmQueryAllocationSize` | fn | 4 |
| 181 | `MmQueryStatistics` | fn | 2 |
| 182 | `MmSetAddressProtect` | fn | 1 |
| 184 | `NtAllocateVirtualMemory` | fn | 9 |
| 199 | `NtFreeVirtualMemory` | fn | 11 |
| 217 | `NtQueryVirtualMemory` | fn | 1 |
| 246 | `ObReferenceObjectByHandle` | fn | 9 |
| 247 | `ObReferenceObjectByName` | fn | 1 |
| 250 | `ObfDereferenceObject` | fn | 16 |
| 252 | `PhyGetLinkState` | fn | 3 |
| 253 | `PhyInitialize` | fn | 2 |
| 259 | `PsThreadObjectType` | data | 0 |
| 260 | `RtlAnsiStringToUnicodeString` | fn | 1 |
| 269 | `RtlCompareMemoryUlong` | fn | 7 |
| 270 | `RtlCompareString` | fn | 1 |
| 279 | `RtlEqualString` | fn | 1 |
| 289 | `RtlInitAnsiString` | fn | 19 |
| 301 | `RtlNtStatusToDosError` | fn | 25 |
| 302 | `RtlRaiseException` | fn | 4 |
| 304 | `RtlTimeFieldsToTime` | fn | 2 |
| 305 | `RtlTimeToTimeFields` | fn | 5 |
| 308 | `RtlUnicodeStringToAnsiString` | fn | 1 |
| 312 | `RtlUnwind` | fn | 1 |
| 322 | `XboxHardwareInfo` | data | 0 |
| 323 | `XboxHDKey` | data | 0 |
| 324 | `XboxKrnlVersion` | data | 0 |
| 325 | `XboxSignatureKey` | data | 0 |
| 326 | `XeImageFileName` | data | 0 |
| 327 | `XeLoadSection` | fn | 1 |
| 328 | `XeUnloadSection` | fn | 1 |
| 335 | `XcSHAInit` | fn | 1 |
| 336 | `XcSHAUpdate` | fn | 1 |
| 337 | `XcSHAFinal` | fn | 1 |
| 338 | `XcRC4Key` | fn | 1 |
| 339 | `XcRC4Crypt` | fn | 1 |
| 340 | `XcHMAC` | fn | 1 |
| 344 | `XcVerifyPKCS1Signature` | fn | 1 |
| 345 | `XcModExp` | fn | 1 |
| 346 | `XcDESKeyParity` | fn | 1 |
| 347 | `XcKeyTable` | fn | 1 |
| 349 | `XcBlockCryptCBC` | fn | 1 |
| 353 | `XboxLANKey` | data | 0 |
| 354 | `XboxAlternateSignatureKeys` | data | 0 |
| 355 | `XePublicKeyData` | data | 0 |
| 356 | `HalBootSMCVideoMode` | data | 0 |
| 357 | `IdexChannelObject` | data | 0 |
| 358 | `HalIsResetOrShutdownPending` | fn | 0 |
| 360 | `HalInitiateShutdown` | fn | 1 |
