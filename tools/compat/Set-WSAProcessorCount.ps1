# SPDX-License-Identifier: BSD-2-Clause-Patent
[CmdletBinding()]
param([Parameter(Mandatory,Position=0)][ValidateRange(1,8)][int] $CpuCount)

$ErrorActionPreference = 'Stop'
$runtime = Join-Path $PSScriptRoot 'Runtime-Vulkan'
$plan = & (Join-Path $PSScriptRoot 'Get-WSAResourcePlan.ps1') -Runtime $runtime -CpuCount $CpuCount -MemoryMiB 2048 -PlanOnly
[IO.File]::WriteAllText((Join-Path $PSScriptRoot 'WSA.processors'), $plan.CpuCount.ToString(), [Text.Encoding]::ASCII)
Write-Output "Android will use $CpuCount virtual processor(s) at the next subsystem start."
