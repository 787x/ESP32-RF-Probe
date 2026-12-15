"""Build protocol-only C tests with ASan. Run in an MSVC developer shell or with gcc/clang."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
probe = root / "components/probe"
sources = [root / "tests/parser_bounds.c", probe / "parse.c", probe / "survey.c"]
cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("gcc") or "cl"
with tempfile.TemporaryDirectory() as folder:
    work = Path(folder)
    # Only the esp_err_t return type is needed for monitor.h declarations.
    (work / "esp_err.h").write_text("typedef int esp_err_t;\n")
    exe = work / ("bounds.exe" if os.name == "nt" else "bounds")
    if Path(cc).stem.lower() == "cl":
        args = ["/nologo", "/std:c17", "/O1", "/fsanitize=address", "/Zi", f"/Fe:{exe}"]
    else:
        args = ["-std=c17", "-g", "-O1", "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-o", exe]
    subprocess.run([cc, *args, "-I.", f"-I{probe}", f"-I{probe / 'include'}", *sources],
                   cwd=work, check=True)
    subprocess.run([exe], cwd=work, check=True)
