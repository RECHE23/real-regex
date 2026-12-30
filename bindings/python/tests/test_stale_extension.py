"""An extension built from other headers than the package's is refused at import, naming both versions."""

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import unittest

import real


class StaleExtension(unittest.TestCase):
    def test_the_extension_is_the_package(self):
        self.assertEqual(real._real.version, real.__version__)  # pylint: disable=protected-access

    def test_another_version_is_refused(self):
        source = pathlib.Path(real.__file__).parent
        with tempfile.TemporaryDirectory() as scratch:
            copy = pathlib.Path(scratch) / "real"
            shutil.copytree(source, copy, ignore=shutil.ignore_patterns("__pycache__"))
            init = copy / "__init__.py"
            text = init.read_text(encoding="utf-8")
            init.write_text(text.replace(f'__version__ = "{real.__version__}"', '__version__ = "1999.1.0"', 1),
                            encoding="utf-8")
            answer = subprocess.run([sys.executable, "-c", "import real"], capture_output=True, text=True,
                                    check=False, cwd=scratch, env={**os.environ, "PYTHONPATH": scratch})
        self.assertNotEqual(answer.returncode, 0)
        self.assertIn(f"the extension was built as {real.__version__}, the package is 1999.1.0", answer.stderr)


if __name__ == "__main__":
    unittest.main()
