"""Local image-export preferences shared with the VR capture module."""

import configparser
from dataclasses import dataclass
import os
from pathlib import Path
import tempfile


SECTION = "VPShotCapture"
MAX_TAKE = 999999


def config_path(saved_dir):
    return saved_dir / "Config" / "VPShotCapture.ini"


def output_root(text, saved_dir):
    text = text.strip().strip('"')
    if not text:
        return saved_dir / "VPShots"
    path = Path(os.path.expandvars(text)).expanduser()
    if not path.is_absolute() or any(ord(c) < 32 for c in text):
        raise ValueError("请输入完整的输出目录，或点击「浏览…」选择。")
    return Path(os.path.normpath(path))


@dataclass(frozen=True)
class CaptureSettings:
    output_dir: str = ""
    scene: str = "01"
    shot: str = "001"
    first_take: int = 1
    show_focal_length: bool = True

    def __post_init__(self):
        for key, label in (("scene", "场号"), ("shot", "镜号")):
            text = getattr(self, key).strip()
            if not 1 <= len(text) <= 64 or text in (".", ".."):
                raise ValueError(f"{label}请填写 1 到 64 个字符。")
            if any(ord(c) < 32 or c in '<>:"/\\|?*' for c in text):
                raise ValueError(f"{label}含有文件名不允许的字符。")
            object.__setattr__(self, key, text)
        if not 1 <= self.first_take <= MAX_TAKE:
            raise ValueError(f"起始机位编号应为 1 到 {MAX_TAKE}。")

    def shot_dir(self, saved_dir):
        return output_root(self.output_dir, saved_dir) / f"{self.scene}场_{self.shot}镜"

    def save(self, saved_dir):
        root = output_root(self.output_dir, saved_dir)
        root.mkdir(parents=True, exist_ok=True)
        path = config_path(saved_dir)
        path.parent.mkdir(parents=True, exist_ok=True)
        # Keep entries unquoted and avoid backslash escapes in the UE INI reader.
        values = (
            f"[{SECTION}]\n"
            f"OutputDir={root.as_posix() if self.output_dir.strip() else ''}\n"
            f"Scene={self.scene}\nShot={self.shot}\nFirstTake={self.first_take}\n"
            f"ShowFocalLength={self.show_focal_length}\n"
        )
        # A shutter press during an edit must read either complete configuration.
        tmp = tempfile.NamedTemporaryFile(mode="w", encoding="utf-8-sig", newline="\n",
                                          dir=path.parent, suffix=".tmp", delete=False)
        try:
            with tmp:
                tmp.write(values)
            os.replace(tmp.name, path)
        finally:
            Path(tmp.name).unlink(missing_ok=True)

    @classmethod
    def load(cls, saved_dir):
        path = config_path(saved_dir)
        if not path.exists():
            return cls()
        parser = configparser.ConfigParser(interpolation=None)
        with path.open(encoding="utf-8-sig") as stream:
            parser.read_file(stream)
        values = parser[SECTION]
        return cls(values.get("OutputDir", ""), values.get("Scene", cls.scene),
                   values.get("Shot", cls.shot), values.getint("FirstTake", cls.first_take),
                   values.getboolean("ShowFocalLength", cls.show_focal_length))


def choose_directory(initial):
    # Use the same native Windows picker as the shot-bookmark Excel panel.
    import tkinter
    from tkinter import filedialog

    root = tkinter.Tk()
    root.withdraw()
    try:
        root.attributes("-topmost", True)
        return filedialog.askdirectory(parent=root, title="选择机位图片输出目录",
                                       initialdir=str(initial), mustexist=True)
    finally:
        root.destroy()
