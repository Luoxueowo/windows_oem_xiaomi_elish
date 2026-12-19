"""Generate DXVK buildenv.h without passing replacement text through sed/shell."""
from argparse import ArgumentParser
from pathlib import Path
import tempfile


def c_string(value: str) -> str:
    """Escape a value for a C string literal."""
    return (value.replace("\\", "\\\\")
                 .replace('"', '\\"')
                 .replace("\r", "")
                 .replace("\n", " "))


def generate(template: Path, output: Path, target: str, compiler: str, compiler_version: str) -> bool:
    text = template.read_text(encoding="utf-8")
    replacements = {
        "@BUILD_TARGET@": c_string(target),
        "@BUILD_COMPILER@": c_string(compiler),
        "@BUILD_COMPILER_VERSION@": c_string(compiler_version),
    }
    for marker, value in replacements.items():
        if marker not in text:
            raise ValueError(f"DXVK buildenv template is missing {marker}")
        text = text.replace(marker, value)
    data = text.encode("utf-8")
    if output.exists() and output.read_bytes() == data:
        return False
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=output.parent, delete=False) as temporary:
        temporary.write(data)
        temporary_path = Path(temporary.name)
    temporary_path.replace(output)
    return True


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--template", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--target", required=True)
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--compiler-version", required=True)
    args = parser.parse_args()
    generate(args.template, args.output, args.target, args.compiler, args.compiler_version)
