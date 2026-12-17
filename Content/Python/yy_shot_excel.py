"""Two-column shot list for Excel, using only the Python bundled with Unreal."""

from html import escape
from math import ceil
import os
from pathlib import Path
import re
from tempfile import NamedTemporaryFile
from unicodedata import east_asian_width
from zipfile import ZIP_DEFLATED, ZipFile


_MAIN = "http://schemas.openxmlformats.org/spreadsheetml/2006/main"
_REL = "http://schemas.openxmlformats.org/officeDocument/2006/relationships"
_PKG = "http://schemas.openxmlformats.org/package/2006/relationships"
_TYPE = "application/vnd.openxmlformats-officedocument.spreadsheetml"

_PARTS = {
    "[Content_Types].xml": f"""<Types xmlns="http://schemas.openxmlformats.org/package/2006/content-types">
      <Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
      <Default Extension="xml" ContentType="application/xml"/>
      <Override PartName="/xl/workbook.xml" ContentType="{_TYPE}.sheet.main+xml"/>
      <Override PartName="/xl/worksheets/sheet1.xml" ContentType="{_TYPE}.worksheet+xml"/>
      <Override PartName="/xl/styles.xml" ContentType="{_TYPE}.styles+xml"/>
    </Types>""",
    "_rels/.rels": f"""<Relationships xmlns="{_PKG}">
      <Relationship Id="rId1" Type="{_REL}/officeDocument" Target="xl/workbook.xml"/>
    </Relationships>""",
    "xl/workbook.xml": f"""<workbook xmlns="{_MAIN}" xmlns:r="{_REL}">
      <bookViews><workbookView activeTab="0"/></bookViews>
      <sheets><sheet name="弧屏书签" sheetId="1" r:id="rId1"/></sheets>
    </workbook>""",
    "xl/_rels/workbook.xml.rels": f"""<Relationships xmlns="{_PKG}">
      <Relationship Id="rId1" Type="{_REL}/worksheet" Target="worksheets/sheet1.xml"/>
      <Relationship Id="rId2" Type="{_REL}/styles" Target="styles.xml"/>
    </Relationships>""",
    "xl/styles.xml": f"""<styleSheet xmlns="{_MAIN}">
      <fonts count="4">
        <font><sz val="11"/><name val="Calibri"/></font>
        <font><b/><sz val="11"/><color rgb="FFFFFFFF"/><name val="Microsoft YaHei UI"/></font>
        <font><b/><sz val="10"/><color rgb="FF006B74"/><name val="Microsoft YaHei UI"/></font>
        <font><sz val="10"/><color rgb="FF1B354A"/><name val="Consolas"/></font>
      </fonts>
      <fills count="4">
        <fill><patternFill patternType="none"/></fill>
        <fill><patternFill patternType="gray125"/></fill>
        <fill><patternFill patternType="solid"><fgColor rgb="FF14374D"/></patternFill></fill>
        <fill><patternFill patternType="solid"><fgColor rgb="FFEDF6F7"/></patternFill></fill>
      </fills>
      <borders count="1"><border><left/><right/><top/><bottom/><diagonal/></border></borders>
      <cellStyleXfs count="1"><xf numFmtId="0" fontId="0" fillId="0" borderId="0"/></cellStyleXfs>
      <cellXfs count="6">
        <xf numFmtId="0" fontId="0" fillId="0" borderId="0" xfId="0"/>
        {''.join(f'''<xf numFmtId="49" fontId="{font}" fillId="{fill}" borderId="0" xfId="0"
                         applyNumberFormat="1" applyFont="1" applyFill="1" applyAlignment="1">
                       <alignment horizontal="left" indent="1" vertical="center" wrapText="1"/>
                     </xf>''' for font, fill in ((1, 2), (2, 0), (3, 0), (2, 3), (3, 3)))}
      </cellXfs>
      <cellStyles count="1"><cellStyle name="Normal" xfId="0" builtinId="0"/></cellStyles>
    </styleSheet>""",
}


def _cell(ref, value, style):
    # Inline strings keep leading zeros and prevent labels from becoming formulas.
    if not isinstance(value, str):
        raise TypeError(f"{ref} 必须是文本。")
    if len(value.encode("utf-16-le")) > 2 * 32767:
        raise ValueError(f"{ref} 超过 Excel 单元格的文本长度上限。")
    if re.search(r"[\x00-\x08\x0b\x0c\x0e-\x1f\ufffe\uffff]", value):
        raise ValueError(f"{ref} 含有无法导出的控制字符。")
    # Excel interprets literal _xNNNN_ tokens as escaped characters.
    value = re.sub(r"_(?=x[0-9A-Fa-f]{4}_)", "_x005F_", value)
    text = escape(value, quote=False).replace("\r", "&#13;")
    return f'<c r="{ref}" t="inlineStr" s="{style}"><is><t xml:space="preserve">{text}</t></is></c>'


def _lines(value, width):
    return sum(max(1, ceil(sum(2 if east_asian_width(c) in "WF" else 1 for c in line) / width))
               for line in value.split("\n"))


def _sheet(rows):
    data = ['<row r="1" ht="30" customHeight="1">' + _cell("A1", "场镜号", 1)
            + _cell("B1", "Transform", 1) + "</row>"]
    for i, (shot, transform) in enumerate(rows, 2):
        if i > 1048576:
            raise ValueError("书签数量超过 Excel 工作表的行数上限。")
        style = 2 if i % 2 == 0 else 4
        cells = _cell(f"A{i}", shot, style) + _cell(f"B{i}", transform, style + 1)
        # Wrap visually without inserting line breaks into the copyable UE text.
        lines = max(_lines(shot, 17), _lines(transform, 96))
        height = min(408, 14 + lines * 17)
        data.append(f'<row r="{i}" ht="{height}" customHeight="1">{cells}</row>')
    area = f"A1:B{len(data)}"
    return f"""<worksheet xmlns="{_MAIN}">
      <dimension ref="{area}"/>
      <sheetViews><sheetView workbookViewId="0" showGridLines="0">
        <pane ySplit="1" topLeftCell="A2" activePane="bottomLeft" state="frozen"/>
        <selection pane="bottomLeft" activeCell="A2" sqref="A2"/>
      </sheetView></sheetViews>
      <sheetFormatPr defaultRowHeight="16"/>
      <cols>
        <col min="1" max="1" width="24" customWidth="1"/>
        <col min="2" max="2" width="117" customWidth="1"/>
      </cols>
      <sheetData>{''.join(data)}</sheetData>
      <autoFilter ref="{area}"/>
    </worksheet>"""


def write_xlsx(path, rows):
    """Atomically write (shot label, UE Transform text) pairs to a local .xlsx file."""
    path = Path(path)
    if path.suffix.lower() != ".xlsx":
        raise ValueError("请选择 .xlsx 文件。")
    sheet = _sheet(rows)
    temp = NamedTemporaryFile(dir=path.parent, prefix=".yy-shot-", suffix=".tmp", delete=False)
    try:
        with temp, ZipFile(temp, "w", compression=ZIP_DEFLATED) as book:
            for name, xml in _PARTS.items():
                book.writestr(name, xml)
            book.writestr("xl/worksheets/sheet1.xml", sheet)
        os.replace(temp.name, path)
    finally:
        Path(temp.name).unlink(missing_ok=True)
