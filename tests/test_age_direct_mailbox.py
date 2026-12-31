from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).parents[1]


class ArroganceDirectMailboxTests(unittest.TestCase):
    def test_harness(self) -> None:
        sources = [
            ROOT / "tests" / "age_direct_mailbox_harness.c",
            ROOT / "core" / "age_direct_mailbox.c",
            ROOT / "core" / "age_kernel_task.c",
        ]
        with tempfile.TemporaryDirectory() as temporary:
            executable = Path(temporary) / "age_direct_mailbox_harness"
            compile_command = [
                "cc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-pedantic",
                f"-I{ROOT / 'include'}",
                f"-I{ROOT}",
                *(str(source) for source in sources),
                "-o",
                str(executable),
            ]
            subprocess.run(compile_command, check=True, cwd=ROOT)
            completed = subprocess.run(
                [str(executable)],
                check=True,
                cwd=ROOT,
                capture_output=True,
                text=True,
            )
            self.assertEqual(
                completed.stdout.strip(),
                "age direct mailbox harness: OK",
            )


if __name__ == "__main__":
    unittest.main()
