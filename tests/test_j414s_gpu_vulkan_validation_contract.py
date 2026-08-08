#!/usr/bin/env python3
"""Static contracts for the autonomous Windows Vulkan soak harness."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
HARNESS = ROOT / "gpu/vktests/validate-vulkan-75.ps1"
VKCUBE = ROOT / "gpu/vktests/vkcube.c"


class J414sGpuVulkanValidationContractTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = HARNESS.read_text()
        cls.vkcube = VKCUBE.read_text()

    def test_every_native_process_is_polled_with_an_absolute_deadline(self):
        self.assertIn("$deadline = $started.AddSeconds($CaseTimeoutSeconds)", self.text)
        self.assertIn("while (-not $process.HasExited -and (Get-Date) -lt $deadline)", self.text)
        self.assertIn("Start-Sleep -Milliseconds 250", self.text)
        self.assertIn("taskkill.exe", self.text)
        self.assertNotRegex(self.text, r"Start-Sleep\s+-Seconds")

    def test_windows_powershell_exit_zero_is_not_lost_to_nullable_cast(self):
        self.assertIn(
            "$exitCode = if ($process.HasExited) { [int]$process.ExitCode }",
            self.text,
        )
        self.assertNotIn("[Nullable[int]]$process.ExitCode", self.text)
        exit_capture = self.text.index("[int]$process.ExitCode")
        status_check = self.text.index("$exitCode -eq 0", exit_capture)
        result = self.text.index("return Add-Result", status_check)
        self.assertLess(exit_capture, status_check)
        self.assertLess(status_check, result)

    def test_windowed_proof_requires_the_physical_console_not_session_zero(self):
        self.assertIn("WTSGetActiveConsoleSessionId", self.text)
        self.assertIn("$script:CurrentSessionId -ne 0", self.text)
        self.assertIn(
            "$script:CurrentSessionId -eq $script:ActiveConsoleSessionId",
            self.text,
        )
        self.assertIn('"interactive-console-session" "FAIL"', self.text)
        self.assertIn("REFUSE WSI proof", self.text)
        self.assertIn("if ($script:RunWindowed)", self.text)
        self.assertNotIn("if (-not $SkipWindowed)", self.text)
        self.assertIn(
            '$windowedCase = $Batch -in @("process-lifetime", "cube120", "long-present")',
            self.text,
        )
        self.assertIn("INTERACTIVE \\(presentable\\)", self.text)
        self.assertIn("missing vkcube WinSta0", self.text)

    def test_success_exit_zero_is_not_collapsed_to_empty_nullable(self):
        self.assertIn("[int]$process.ExitCode", self.text)
        self.assertNotIn("[Nullable[int]]$process.ExitCode", self.text)

    def test_semantic_failure_marker_overrides_process_exit_zero(self):
        self.assertIn("foreach ($outputPath in @($stdout, $stderr))", self.text)
        self.assertIn("-Pattern '^\\s*FAIL:|DRM_IOCTL_.+ failed:|Assertion failed:'", self.text)
        self.assertIn("$null -eq $semanticFailure", self.text)
        marker_scan = self.text.index("$semanticFailure = $null")
        exit_gate = self.text.index("$exitCode -eq 0", marker_scan)
        result = self.text.index("return Add-Result", exit_gate)
        self.assertLess(marker_scan, exit_gate)
        self.assertLess(exit_gate, result)

    def test_offscreen_pixel_failure_has_an_explicit_nonzero_contract(self):
        self.assertIn("14 offscreen pixel validation failed", self.vkcube)
        self.assertIn('lg("OFFSCREEN_RESULT=FAIL exit=14\\n")', self.vkcube)
        self.assertIn("return 14;", self.vkcube)
        self.assertIn('lg("OFFSCREEN_RESULT=PASS exit=0\\n")', self.vkcube)
        self.assertRegex(
            self.vkcube,
            re.compile(r"int oc = render_offscreen.*?return oc;", re.DOTALL),
        )

    def test_required_execution_ladder_and_lifetime_stress_are_present(self):
        ordered = [
            '==== batch capability ====',
            '==== batch compute ====',
            '==== batch image-offscreen ====',
            '==== batch process-lifetime ====',
            '==== batch cube120 ====',
            '==== batch long-present ====',
        ]
        offsets = [self.text.index(marker) for marker in ordered]
        self.assertEqual(offsets, sorted(offsets))
        self.assertIn('@("--offscreen", "--meta-clear")', self.text)
        self.assertIn('@("--offscreen", "--no-readback")', self.text)
        self.assertIn('@("--offscreen")', self.text)
        self.assertIn('@("--offscreen", "--cull", "none")', self.text)
        self.assertIn('@("--frames", "1")', self.text)
        self.assertIn('@("--frames", "120")', self.text)
        self.assertIn('@("--frames", "$LongFrames")', self.text)
        self.assertIn('$i -le $RepeatCount', self.text)

    def test_each_batch_is_followed_by_registry_and_submit_health(self):
        for batch in (
            "baseline",
            "capability",
            "compute",
            "image-offscreen",
            "process-lifetime",
            "cube120",
            "long-present",
        ):
            self.assertIn(f'Invoke-BatchHealth "{batch}"', self.text)
        self.assertIn("AppleAgxGpuLastCompletionFailureV1", self.text)
        self.assertIn("AppleAgxGpuLastCompletionApplyFailureV1", self.text)
        self.assertIn('"submit-health" $script:SubmitQuery', self.text)
        self.assertIn("poison_reason", self.text)
        self.assertIn("failure_stage", self.text)
        self.assertIn("raw_hex", self.text)
        self.assertIn("changed_from_baseline", self.text)
        self.assertIn('"completion-telemetry-unchanged"', self.text)

    def test_vulkan_14_and_conformance_claims_are_fail_closed(self):
        self.assertRegex(
            self.text,
            re.compile(r"apiVersion\\s\*:\\s\*.*major.*minor", re.DOTALL),
        )
        self.assertIn('"vulkan-1.4-advertised"', self.text)
        self.assertIn('"--deqp-case=$DeqpCase"', self.text)
        self.assertIn("Vulkan CTS binary absent; no conformance claim", self.text)
        self.assertIn("[switch]$RequireCts", self.text)

    def test_artifacts_make_every_run_auditable(self):
        for artifact in (
            '"assets.json"',
            '"results.csv"',
            '"summary.json"',
            '"suite.log"',
            '".stdout.txt"',
            '".stderr.txt"',
        ):
            self.assertIn(artifact, self.text)
        self.assertIn("Get-FileHash", self.text)
        self.assertIn("exit_code", self.text)
        self.assertIn("duration_seconds", self.text)

    def test_candidate_is_explicit_and_recorded(self):
        self.assertIn('[string]$Candidate = "0.13.0.83"', self.text)
        self.assertIn('Write-SuiteLog "Aurora Vulkan $Candidate validation"', self.text)
        self.assertIn("candidate = $Candidate", self.text)

    def test_harness_preserves_first_failure_evidence(self):
        lowered = self.text.lower()
        self.assertNotIn("remove-itemproperty", lowered)
        self.assertNotIn("clear-itemproperty", lowered)
        self.assertNotIn("reg delete", lowered)
        self.assertIn("never clears", lowered)

    def test_windowed_semantics_exclude_health_and_require_frame_proof(self):
        self.assertIn('$Name -ne "submit-health"', self.text)
        self.assertIn('DRM_IOCTL_.+ failed:', self.text)
        self.assertIn('Assertion failed:', self.text)
        self.assertIn('[Array]::IndexOf($Arguments, "--frames")', self.text)
        self.assertIn('"frames rendered:\\s+{0}\\b"', self.text)
        self.assertIn('"missing exact frames-rendered proof', self.text)

    def test_cube_watchdog_names_the_blocked_vulkan_call(self):
        for stage in (
            "WD_STAGE_WAIT_FENCE",
            "WD_STAGE_ACQUIRE_IMAGE",
            "WD_STAGE_QUEUE_SUBMIT",
            "WD_STAGE_QUEUE_PRESENT",
        ):
            self.assertIn(stage, self.vkcube)
        self.assertIn('"      frame=%ld stage=%s\\n"', self.vkcube)
        self.assertIn("r = pfn_vkWaitForFences", self.vkcube)
        self.assertIn('"FAIL: vkWaitForFences -> %s', self.vkcube)
        self.assertIn("r = pfn_vkResetFences", self.vkcube)


if __name__ == "__main__":
    unittest.main()
