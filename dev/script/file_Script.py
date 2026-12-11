"""将 C/C++ 源文件中的项目自有头文件改为正确的相对路径。"""

from pathlib import Path
import re


PROJECT_DIR = Path(__file__).resolve().parents[2]
SOURCE_DIR = PROJECT_DIR / "dev" / "src"
HEADER_DIR = PROJECT_DIR / "dev" / "hand"
INCLUDE_PATTERN = re.compile(
    r'^(\s*#\s*include\s*)([<"])([^>"]+)([>"])',
    re.MULTILINE,
)


def main():
    header_names = {path.name.lower() for path in HEADER_DIR.glob("*.h")}
    if not SOURCE_DIR.is_dir():
        raise FileNotFoundError(f"源文件目录不存在：{SOURCE_DIR}")
    if not HEADER_DIR.is_dir():
        raise FileNotFoundError(f"头文件目录不存在：{HEADER_DIR}")

    for source_path in sorted(SOURCE_DIR.iterdir()):
        if not source_path.is_file() or source_path.suffix.lower() not in {".c", ".cpp"}:
            continue

        source_bytes = source_path.read_bytes()
        has_bom = source_bytes.startswith(b"\xef\xbb\xbf")
        original = source_bytes.decode("utf-8-sig")

        def fix_include(match):
            include_path = match.group(3).replace("\\", "/")
            if Path(include_path).name.lower() not in header_names:
                return match.group(0)

            header_name = Path(include_path).name
            return f'{match.group(1)}"../hand/{header_name}"'

        updated = INCLUDE_PATTERN.sub(fix_include, original)
        if updated != original:
            updated_bytes = updated.encode("utf-8")
            if has_bom:
                updated_bytes = b"\xef\xbb\xbf" + updated_bytes
            source_path.write_bytes(updated_bytes)
            print(f"Updated: {source_path.name}")


if __name__ == "__main__":
    main()
