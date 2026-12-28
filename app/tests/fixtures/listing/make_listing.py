# Writes the listing fixtures for debug_listing_test in rmac's -l layout (listing.c: LN_COL 0, LOC_COL 7, DATA_COL 17,
# 20 data columns, TAG_COL 38, SRC_COL 40; equates "=%08X" at column 16).
import sys
out = sys.argv[1]

def row(num, loc, data, tag, src):
    img = [' '] * 40
    if num is not None:
        img[0:5] = list('%5d' % num)
    if loc is not None:
        img[7:15] = list('%08X' % loc)
    if data:
        img[17:17 + len(data)] = list(data)
    img[38] = tag
    return ''.join(img) + src

def equ(num, value, src):
    img = [' '] * 40
    img[0:5] = list('%5d' % num)
    img[16:25] = list('=%08X' % value)
    return ''.join(img) + src

def code(num, loc, hexbytes, tag, src):
    """Splits at 10 bytes like listeol(): the next row has only the location and the bytes."""
    rows = []
    first = True
    while True:
        chunk, hexbytes = hexbytes[:20], hexbytes[20:]
        rows.append(row(num if first else None, loc, chunk, tag if first else ' ', src if first else ''))
        if first:
            src = ''
        first = False
        loc += len(chunk) // 2
        if not hexbytes:
            return rows

game, inc = [], []
L = []   # (kind, args...)

def header(page):
    return [ '', '%-40s%-20s Page %-4d    %s %s        RMAC %01i.%01i.%02i (%s)' % ('', 'game.s', page, '7:42:10 pm', '17-Dec-2026', 2, 2, 25, 'Unix'), '', '']

lines = []
lines += header(1)
n = 0
def nl():
    global n
    n += 1
    return n
lines.append(row(nl(), None, '', ' ', '; listing fixture for debug_listing_test (#1313)'))
lines.append(row(nl(), None, '', ' ', '\t.include\t"jaguar.inc"'))
# jaguar.inc, lines 1-4
lines.append(row(1, None, '', ' ', '; two registers'))
lines.append(equ(2, 0xF02110, 'G_PC\tequ\t$F02110'))
lines.append(equ(3, 0xF00058, 'BG\tequ\t$F00058'))
lines.append(row(4, None, '', ' ', '; end of jaguar.inc'))
lines.append(row(nl(), None, '', ' ', '\t.68000'))
lines.append(row(nl(), None, '', ' ', '\t.text'))
lines.append(row(nl(), None, '', ' ', '\t.macro\tsetbg'))
lines.append(row(nl(), None, '', '.', '\tmove.w\t#\\1,BG'))
lines.append(row(nl(), None, '', '.', '\t.endm'))
lines.append(row(nl(), None, '', ' ', 'start:'))
lines += code(nl(), 0x00, '207Cxxxxxxxx', ' ', '\tmove.l\t#gpu_code,a0\t; relocated')
lines += code(nl(), 0x06, '43F900F03000', ' ', '\tlea\t$F03000,a1')
lines += code(nl(), 0x0C, '303C0003', ' ', '\tmove.w\t#(gpu_end-gpu_code)/4-1,d0')
lines += code(nl(), 0x10, '22D8', ' ', '.copy:\tmove.l\t(a0)+,(a1)+')
lines += code(nl(), 0x12, '51C8FFFC', ' ', '\tdbra\td0,.copy')
lines += code(nl(), 0x16, '4EB9xxxxxxxx', ' ', '\tjsr\tinit')
setbg = nl()
lines.append(row(setbg, None, '', ' ', '\tsetbg\t$1234'))
lines += code(None, 0x1C, '33FC123400F00058', '@', '\tmove.w\t#$1234,BG')
lines += code(nl(), 0x24, '4E71', ' ', 'loop:\tnop')
lines += code(nl(), 0x26, '60FC', ' ', '\tbra.s\tloop')
lines += code(nl(), 0x28, '323C1234', ' ', 'init:\tmove.w\t#$1234,d1')
lines += code(nl(), 0x2C, '4E75', ' ', '\trts')
lines += code(nl(), 0x2E, '48656C6C6F204A616775617221 00'.replace(' ', ''), ' ', 'msg:\tdc.b\t"Hello Jaguar!",0')
lines.append(row(nl(), 0x3C, '', ' ', '\tds.l\t4'))
lines.append(row(nl(), None, '', ' ', '\t.gpu'))
lines.append(row(nl(), None, '', ' ', '\t.org\t$F03000'))
# page 2
lines.append('\f')
lines += header(2)
lines.append(row(nl(), None, '', ' ', 'gpu_code:'))
lines += code(nl(), 0x4C, '9801005800F0', ' ', '\tmovei\t#BG,r1')
lines += code(nl(), 0x52, '8C02', ' ', '\tmoveq\t#0,r2')
lines += code(nl(), 0x54, '0822', ' ', 'gloop:\taddq\t#1,r2')
lines += code(nl(), 0x56, 'BC22', ' ', '\tstore\tr2,(r1)')
lines += code(nl(), 0x58, 'D7A0', ' ', '\tjr\tgloop')
lines += code(nl(), 0x5A, 'E400', ' ', '\tnop')
lines.append(row(nl(), None, '', ' ', 'gpu_end:'))
lines.append(row(nl(), None, '', ' ', '\t.68000'))
lines += code(nl(), 0x5C, '343C5555', ' ', 'dup1:\tmove.w\t#$5555,d2')
lines += code(nl(), 0x60, '5242', ' ', '\taddq.w\t#1,d2')
lines += code(nl(), 0x62, '4E75', ' ', '\trts')
lines += code(nl(), 0x64, '343C5555', ' ', 'dup2:\tmove.w\t#$5555,d2')
lines += code(nl(), 0x68, '5242', ' ', '\taddq.w\t#1,d2')
lines += code(nl(), 0x6A, '4E75', ' ', '\trts')
# The last line: listeol() runs at EOF with curlineno unchanged, so rmac prints no number for it.
lines.append(row(None, None, '', ' ', '; the end'))

with open(out + '/game.prn', 'w', newline='\n') as f:
    f.write('\n'.join(lines) + '\n')
# -l*: no pagination, so no headers and no form feeds
plain = []
skip = 0
for i, l in enumerate(lines):
    if skip:
        skip -= 1
        continue
    if l == '\f':
        continue
    if ' Page ' in l and 'RMAC' in l:
        skip = 2   # subtitle, blank
        if plain and plain[-1] == '':
            plain.pop()
        continue
    plain.append(l)
while plain and plain[0] == '':
    plain.pop(0)
with open(out + '/game-nopage.lst', 'w', newline='\n') as f:
    f.write('\n'.join(plain) + '\n')
print(n, 'lines in game.s')
