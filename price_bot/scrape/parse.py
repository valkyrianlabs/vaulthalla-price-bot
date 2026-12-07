from __future__ import annotations

import re
from dataclasses import dataclass
from decimal import Decimal

from bs4 import BeautifulSoup


def text_from_html(payload: bytes) -> str:
    soup = BeautifulSoup(payload, "lxml")
    return soup.get_text("\n", strip=True)


def flat_text(payload: bytes) -> str:
    """Page text with every whitespace run (including element boundaries) collapsed to a space.

    Pricing pages split one figure across elements ("$<span>6.95</span>/TB"), so patterns run
    against this form and allow whitespace between the sign, the number and the unit.
    """
    text = text_from_html(payload) if b"<html" in payload[:4096].lower() else payload.decode()
    return re.sub(r"\s+", " ", text)


def require_phrases(text: str, phrases: list[str]) -> None:
    lowered = text.lower()
    missing = [phrase for phrase in phrases if phrase.lower() not in lowered]
    if missing:
        raise ValueError(f"Parser sentinel phrase(s) missing: {', '.join(missing)}")


def decimal_after(pattern: str, text: str, *, label: str) -> Decimal:
    match = re.search(pattern, text, flags=re.IGNORECASE | re.MULTILINE | re.DOTALL)
    if not match:
        raise ValueError(f"Could not parse decimal for {label}")
    return Decimal(match.group(1).replace(",", ""))


def first_decimal(patterns: list[str], text: str, *, label: str) -> Decimal:
    """The decimal captured by the first pattern that matches, tried in order."""
    for pattern in patterns:
        match = re.search(pattern, text, flags=re.IGNORECASE | re.MULTILINE | re.DOTALL)
        if match:
            return Decimal(match.group(1).replace(",", ""))
    raise ValueError(f"Could not parse decimal for {label}")


def agreeing_decimal(patterns: list[str], text: str, *, label: str) -> Decimal:
    """The decimal every matching pattern agrees on.

    A page that states one price in several places (a plan card and a comparison table) is read
    in each; at least one must match, and two places that disagree fail the parse instead of
    publishing whichever was read first.
    """
    found: dict[str, Decimal] = {}
    for pattern in patterns:
        match = re.search(pattern, text, flags=re.IGNORECASE | re.MULTILINE | re.DOTALL)
        if match:
            found[pattern] = Decimal(match.group(1).replace(",", ""))
    if not found:
        raise ValueError(f"Could not parse decimal for {label}")
    values = set(found.values())
    if len(values) > 1:
        raise ValueError(f"{label}: the page states different figures {sorted(map(str, values))}")
    return values.pop()


def price_in(cell: str, *, label: str) -> Decimal:
    """The first dollar figure in a table cell."""
    match = re.search(r"\$\s*([0-9][0-9.,]*)", cell)
    if not match:
        raise ValueError(f"Could not parse decimal for {label} from {cell!r}")
    return Decimal(match.group(1).replace(",", "").rstrip("."))


def _cell_text(cell) -> str:
    return re.sub(r"\s+", " ", cell.get_text(" ", strip=True)).strip()


@dataclass(frozen=True)
class HtmlTable:
    """An HTML table keyed by column header and row label (whitespace collapsed).

    Rows with a single cell (section captions spanning the table) are skipped.
    """

    headers: tuple[str, ...]
    rows: dict[str, tuple[str, ...]]

    def column(self, header: str) -> int:
        for index, name in enumerate(self.headers):
            if name.lower() == header.lower():
                return index
        raise ValueError(f"table has no {header!r} column (columns: {list(self.headers)})")

    def cell(self, row_label: str, header: str) -> str:
        row = self.rows.get(row_label.lower())
        if row is None:
            raise ValueError(f"table has no {row_label!r} row")
        index = self.column(header)
        if index >= len(row):
            raise ValueError(f"table row {row_label!r} has no {header!r} cell")
        return row[index]


def html_tables(payload: bytes) -> list[HtmlTable]:
    soup = BeautifulSoup(payload, "lxml")
    tables: list[HtmlTable] = []
    for table in soup.find_all("table"):
        header_row = table.find("tr")
        if header_row is None:
            continue
        headers = tuple(_cell_text(cell) for cell in header_row.find_all(["th", "td"]))
        rows: dict[str, tuple[str, ...]] = {}
        for row in header_row.find_all_next("tr"):
            if row.find_parent("table") is not table:
                continue
            cells = [_cell_text(cell) for cell in row.find_all(["td", "th"])]
            if len(cells) < 2:
                continue
            rows.setdefault(cells[0].lower(), tuple(cells))
        tables.append(HtmlTable(headers=headers, rows=rows))
    return tables


def find_table(payload: bytes, headers: list[str], *, label: str) -> HtmlTable:
    """The first table whose header row names every one of ``headers``."""
    wanted = {header.lower() for header in headers}
    for table in html_tables(payload):
        if wanted <= {name.lower() for name in table.headers}:
            return table
    raise ValueError(f"{label}: no pricing table with columns {headers}")
