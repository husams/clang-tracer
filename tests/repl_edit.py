"""External editor integration checks; no tracing server is required."""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile


def main():
    console = os.path.abspath(sys.argv[1])
    with tempfile.TemporaryDirectory(prefix="tracer-edit-") as directory:
        root = Path(directory)
        tmp = root / "temporary files"
        tmp.mkdir()
        editor = root / "fake editor.py"
        editor.write_text("""import os, pathlib, sys
assert sys.argv[1] == 'argument with spaces'
path = pathlib.Path(sys.argv[2])
with open(os.environ['EDIT_LOG'], 'a') as log:
    log.write(str(path) + '\\n')
if 'EDIT_SOURCE' in os.environ:
    path.write_text(os.environ['EDIT_SOURCE'])
sys.exit(int(os.environ.get('EDIT_STATUS', '0')))
""")
        log = root / "paths.log"
        env = dict(os.environ, TMP=str(tmp), EDIT_LOG=str(log), NO_COLOR="1",
                   EDITOR=f"{shlex.quote(sys.executable)} {shlex.quote(str(editor))} 'argument with spaces'")

        def run(commands, *, source=None, status=0, fail_fast=True, editor_value=None):
            settings = dict(env, EDIT_STATUS=str(status))
            if source is not None:
                settings["EDIT_SOURCE"] = source
            if editor_value is not None:
                settings["EDITOR"] = editor_value
            options = ["--fail-fast"] if fail_fast else []
            result = subprocess.run([console, *options], input=commands, cwd=root,
                                    env=settings, text=True, capture_output=True, timeout=30)
            assert list(tmp.iterdir()) == [], (result, list(tmp.iterdir()))
            return result

        def success(result, marker):
            assert result.returncode == 0, (result.stdout, result.stderr)
            assert marker in result.stdout, (result.stdout, result.stderr)

        success(run('%edit\nstd::cout << "EDIT=" << edited << std::endl;\n%quit\n',
                    source="int edited = 42;\n"), "EDIT=42")
        generated = Path(log.read_text().splitlines()[-1])
        assert generated.parent == tmp and generated.suffix == ".cpp"
        assert not generated.exists()

        for extension in ("cpp", "cc", "cxx", "c++", "C", "cp", "CPP"):
            filename = f"saved file.{extension}"
            success(run(f'%edit "{filename}"\nstd::cout << "NAMED=" << named << std::endl;\n%quit\n',
                        source="int named = 17;\n"), "NAMED=17")
            assert (root / filename).read_text() == "int named = 17;\n"

        # Existing named files are not truncated before opening the editor.
        success(run('%edit "saved file.cpp"\nstd::cout << "KEPT=" << named << std::endl;\n%quit\n'), "KEPT=17")
        success(run('%edit\n%status\n%quit\n', source=""), "ready=unconnected")

        # Script commands, C++ declarations, continuations, nested scripts and
        # interceptor blocks all consume the edited source before returning to stdin.
        (root / "nested.repl").write_text("int nested = 3;\n")
        script = root / "setup.repl"
        script.write_text('%help \\\n  cpp load\n%edit nested.repl\n'
                          '%interceptor edit draft\n// edited draft\n.end\n'
                          'int scripted = nested + 8;\n')
        success(run('%edit setup.repl\nstd::cout << "SCRIPT=" << scripted << std::endl;\n%quit\n'), "SCRIPT=11")
        assert script.exists()

        quit_script = root / "quit.repl"
        quit_script.write_text("%quit\n%status\n")
        result = run("%edit quit.repl\n%status\n")
        assert result.returncode == 0 and "ready=unconnected" not in result.stdout, result

        result = run("%edit\n%status\n", source="int invalid = ;\n")
        assert result.returncode == 1 and "ready=unconnected" not in result.stdout, result
        result = run("%edit\n%status\n%quit\n", source="int invalid = ;\n", fail_fast=False)
        assert result.returncode == 1 and "ready=unconnected" in result.stdout, result
        result = run("%edit failed.cpp\n", source="int invalid = ;\n")
        assert result.returncode == 1 and (root / "failed.cpp").exists(), result

        for status in (7, 130):
            result = run("%edit\n", source="int uncompiled = 1;\n", status=status)
            assert result.returncode == 1 and f"status {status}" in result.stderr, result
        for editor_value in ("", "/nonexistent/editor"):
            result = run("%edit\n", editor_value=editor_value)
            assert result.returncode == 1, result
        result = run("%edit invalid.txt\n")
        assert result.returncode == 1 and not (root / "invalid.txt").exists(), result

        # A continuation at script EOF must not consume a line from stdin.
        (root / "incomplete.repl").write_text("%help \\\n")
        result = run("%edit incomplete.repl\n%status\n%quit\n", fail_fast=False)
        assert result.returncode == 1 and "incomplete REPL command continuation" in result.stderr, result
        assert "ready=unconnected" in result.stdout, result
        print("REPL edit integration tests passed")


if __name__ == "__main__":
    main()
