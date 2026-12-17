##
#  Xiaomi Mi MIX 3 (perseus, SDM845) UniXNU UEFI platform DSC
#  SPDX-License-Identifier: BSD-2-Clause-Patent
##

[Defines]
  PLATFORM_NAME                  = perseus
  PLATFORM_GUID                  = A7E4B219-4C8D-4F31-9E2A-61B8C3D50E4F
  PLATFORM_VERSION               = 0.1
  DSC_SPECIFICATION              = 0x00010005
  OUTPUT_DIRECTORY               = Build/perseusPkg
  SUPPORTED_ARCHITECTURES        = AARCH64
  BUILD_TARGETS                  = RELEASE|DEBUG
  SKUID_IDENTIFIER               = DEFAULT
  FLASH_DEFINITION               = perseusPkg/perseus.fdf
  USE_CUSTOM_DISPLAY_DRIVER      = 0
  UNIXNU_PAYLOAD                 = 1

!include NapaliPkg/NapaliPkg.dsc.inc

[PcdsFixedAtBuild]
  # DDR Memory
  gArmTokenSpaceGuid.PcdSystemMemoryBase|0x80000000

  # UEFI Stack
  gArmPlatformTokenSpaceGuid.PcdCPUCoresStackBase|0x9FF90000
  gArmPlatformTokenSpaceGuid.PcdCPUCorePrimaryStackSize|0x40000

  # SMBIOS
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemManufacturer|"Xiaomi"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemModel|"Mi Mix 3"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailModel|"perseus"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemRetailSku|"Mi_Mix_3_perseus"
  gSiliciumPkgTokenSpaceGuid.PcdSmbiosSystemBoardModel|"Mi Mix 3"

  # Simple Frame Buffer (Xiaomi Mi MIX 3: 1080x2340, cont_splash @ 0x9D400000)
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferWidth|1080
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferHeight|2340
  gSiliciumPkgTokenSpaceGuid.PcdFrameBufferColorDepth|32

  # Platform PEI
  gQcomPkgTokenSpaceGuid.PcdPlatformType|"LA"

[LibraryClasses]
  # Memory & QCOM Libraries
  MemoryMapLib|perseusPkg/Library/MemoryMapLib/MemoryMapLib.inf
  ConfigurationMapLib|perseusPkg/Library/ConfigurationMapLib/ConfigurationMapLib.inf

!if $(UNIXNU_PAYLOAD) == 1
  UniXNULib|UniXNUPkg/Library/UniXNULib/UniXNULib.inf
  FdtLib|MdePkg/Library/BaseFdtLib/BaseFdtLib.inf
  HobLib|MdePkg/Library/DxeHobLib/DxeHobLib.inf
!endif

[Components]
!if $(UNIXNU_PAYLOAD) == 1
  UniXNUPkg/Application/UniXNU/UniXNU.inf
  UniXNUPkg/Driver/UniXNUDxe/UniXNUDxe.inf
  UniXNUPkg/Driver/UniXNURamDiskDxe/UniXNURamDiskDxe.inf
  DarwinBootPkg/Driver/DarwinBoot.inf
!endif

  # Break PcdDxe self-deadlock on SDM845 Mu-Silicium (same as OvmfPkgX64.dsc)
  MdeModulePkg/Universal/PCD/Dxe/Pcd.inf {
    <LibraryClasses>
      PcdLib|MdePkg/Library/BasePcdLibNull/BasePcdLibNull.inf
  }
