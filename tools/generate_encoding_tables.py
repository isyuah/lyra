#!/usr/bin/env python3
"""Regenerate runtime text mappings from the Unicode and ICU mapping data."""

from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import urllib.request


ROOT = Path(__file__).resolve().parents[1] / 'runtime' / 'encoding-data'
UNICODE = 'https://www.unicode.org/Public/MAPPINGS/'
ICU = 'https://raw.githubusercontent.com/unicode-org/icu/release-77-1/'
ISO_PARTS = (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 14, 15, 16)
MAPPINGS = {
    'windows1252': UNICODE + 'VENDORS/MICSFT/WINDOWS/CP1252.TXT',
    **{f'iso8859_{part}': UNICODE + f'ISO8859/8859-{part}.TXT' for part in ISO_PARTS},
    'gbk': ICU + 'icu4c/source/data/mappings/windows-936-2000.ucm',
    'gb18030': ICU + 'icu4c/source/data/mappings/gb18030-2022.ucm',
    'shiftJis': UNICODE + 'OBSOLETE/EASTASIA/JIS/SHIFTJIS.TXT',
    'eucKr': UNICODE + 'OBSOLETE/EASTASIA/KSC/KSC5601.TXT',
    'big5': UNICODE + 'OBSOLETE/EASTASIA/OTHER/BIG5.TXT',
}


def fetch(url):
    with urllib.request.urlopen(url, timeout=30) as response:
        return response.read().decode('utf-8')


def unicode_mapping(text):
    # KSC5601.TXT contains a third (ISO 2022) column before the character name.
    entries = re.findall(r'^0x([0-9A-Fa-f]+)[ \t]+0x([0-9A-Fa-f]+)(?=\s|$)', text, re.M)
    return {int(code, 16): int(point, 16) for code, point in entries}


def icu_mapping(text):
    entries = re.findall(r'^<U([0-9A-F]+)>\s+((?:\\x[0-9a-fA-F]{2})+)\s+\|([0-4])', text, re.M)
    return [(int(point, 16), int(raw.replace('\\x', ''), 16), int(flag)) for point, raw, flag in entries]


def linear(code):
    first, second, third, fourth = code.to_bytes(4, 'big')
    return ((first - 0x81) * 10 + second - 0x30) * 1260 + (third - 0x81) * 10 + fourth - 0x30


def gb18030_tables(text, implementation):
    rows = icu_mapping(text)
    encoded = {point: code for point, code, flag in rows if flag == 0 and code <= 0xffff}
    decoded = {code: point for point, code, flag in rows if flag in (0, 3) and code <= 0xffff}
    # Keep the specified 2022 mappings for these two sequences. ICU also accepts browser aliases.
    del decoded[0x80]
    decoded[0xa3a0] = 0xe5e5
    encoded[0xe5e5] = 0xa3a0
    from_four = {point: linear(code) for point, code, flag in rows if flag == 0 and code > 0xffff}
    to_four = {linear(code): point for point, code, flag in rows if flag in (0, 3) and code > 0xffff}
    table = implementation.split('gb18030Ranges[14][4]', 1)[1].split('};', 1)[0]
    ranges = re.findall(r'\{(0x[0-9A-F]+),\s*(0x[0-9A-F]+), LINEAR\((0x[0-9A-F]+)\), LINEAR\((0x[0-9A-F]+)\)\}', table)
    assert len(ranges) == 14
    for start, end, first, last in ([int(value, 16) for value in row] for row in ranges):
        assert end - start == linear(last) - linear(first)
        if start == 0x10000:  # The supplementary range is encoded directly.
            assert linear(first) == 189000 and end == 0x10ffff
            continue
        for point in range(start, end + 1):
            ordinal = linear(first) + point - start
            from_four.setdefault(point, ordinal)
            assert to_four.setdefault(ordinal, point) == point
    # The 2022 repertoire replaces 18 older private-use assignments with defined characters.
    replaced = {point for point, _, flag in rows if flag == 1}
    assert len(replaced) == 18
    scalars = set(range(0xd800)) | set(range(0xe000, 0x10000))
    assert set(encoded) | set(from_four) == scalars - replaced
    assert all(decoded.get(code) == point for point, code in encoded.items())
    assert all(to_four[ordinal] == point for point, ordinal in from_four.items())
    return decoded, encoded, to_four, from_four


def mapping_pair(name, text):
    if name == 'gbk':
        rows = icu_mapping(text)
        return ({code: point for point, code, flag in rows if flag in (0, 3)},
                {point: code for point, code, flag in rows if flag == 0})
    decoded = unicode_mapping(text)
    if name == 'eucKr':
        decoded = {code: point for code, point in decoded.items() if 0xa1 <= code >> 8 <= 0xfe and 0xa1 <= code & 0xff <= 0xfe}
    decoded.update((byte, byte) for byte in range(128))
    encoded = {point: code for code, point in sorted(decoded.items(), reverse=True)}
    if name == 'shiftJis':
        encoded.update({0x00a5: 0x5c, 0x203e: 0x7e})
    return decoded, encoded


def render_map(name, mapping):
    assert len(mapping) > 128 and all(mapping[byte] == byte for byte in range(128))
    assert all(key <= 0xffff and value <= 0xffff and value != 0 for key, value in mapping.items() if key >= 128)
    values = [f'0x{key:04x}{value:04x},' for key, value in sorted(mapping.items()) if key >= 128]
    lines = ['    ' + ' '.join(values[i:i + 8]) for i in range(0, len(values), 8)]
    return f'constexpr uint32_t {name}[] = {{\n' + '\n'.join(lines) + '\n};\n'


def render_ranges(name, mapping):
    ranges = []
    for key, value in sorted(mapping.items()):
        if ranges and key == ranges[-1][1] + 1 and value == ranges[-1][2] + key - ranges[-1][0]:
            ranges[-1][1] = key
        else:
            ranges.append([key, key, value])
    lines = (f'    {{0x{start:04x}, 0x{end:04x}, 0x{value:04x}}},\n' for start, end, value in ranges)
    return f'constexpr Range {name}[] = {{\n' + ''.join(lines) + '};\n'


def main():
    names = list(MAPPINGS)
    urls = [*MAPPINGS.values(), ICU + 'icu4c/source/common/ucnvmbcs.cpp', ICU + 'LICENSE']
    with ThreadPoolExecutor(max_workers=8) as executor:
        *inputs, implementation, license_text = executor.map(fetch, urls)
    output = ['// Generated by tools/generate_encoding_tables.py. See UNICODE-LICENSE.\n']
    for name, text in zip(names, inputs, strict=True):
        if name == 'gb18030':
            decoded, encoded, to_four, from_four = gb18030_tables(text, implementation)
            output.append(render_ranges('gbFourToUnicode', to_four))
            output.append(render_ranges('gbUnicodeToFour', from_four))
        else:
            decoded, encoded = mapping_pair(name, text)
        output.append(render_map(name + 'Decode', decoded))
        output.append(render_map(name + 'Encode', encoded))
    ROOT.mkdir(exist_ok=True)
    (ROOT / 'mappings.inc').write_text('\n'.join(output), encoding='ascii', newline='\n')
    notices = [license_text.rstrip(), 'Source mapping notices']
    for url, text in zip(MAPPINGS.values(), inputs, strict=True):
        header = re.split(r'^(?:0x[0-9A-Fa-f]+[ \t]|CHARMAP\b)', text, maxsplit=1, flags=re.M)[0]
        notices.append(url + '\n' + header.strip())
    normalized = '\n'.join(line.rstrip() for line in '\n\n'.join(notices).splitlines())
    (ROOT / 'UNICODE-LICENSE').write_text(normalized + '\n', encoding='utf-8', newline='\n')


if __name__ == '__main__':
    main()
