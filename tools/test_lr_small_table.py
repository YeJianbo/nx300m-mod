from pathlib import Path
import re
import xml.etree.ElementTree as ET
from build_lumix_lightroom_profiles import _encode_table, _resample
from nx300m_lut_core import parse_lut_file

ROOT = Path(__file__).resolve().parents[1]
TEMPLATE = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\清新蓝.xmp')
SOURCE = ROOT / 'looks/kodak-5219/source.cube'
TARGET = Path(r'./local/developer\AppData\Roaming\Adobe\CameraRaw\Settings\NX300M 兼容测试.xmp')

def main():
    text = TEMPLATE.read_text(encoding='utf-8')
    table_id, payload, _ = _encode_table(_resample(parse_lut_file(SOURCE).lut, 9))
    text = re.sub(r'crs:RGBTable="[A-F0-9]+"', f'crs:RGBTable="{table_id}"', text, count=1)
    text = re.sub(r'crs:Table_[A-F0-9]+="[^"]*"',
                  f'crs:Table_{table_id}="{payload}"', text, count=1)
    text = re.sub(r'<rdf:li xml:lang="x-default">.*?</rdf:li>',
                  '<rdf:li xml:lang="x-default">NX300M 兼容测试</rdf:li>',
                  text, count=2)
    TARGET.write_text(text, encoding='utf-8', newline='\n')
    ET.parse(TARGET)
    print(TARGET, len(payload), 'template', len(template_text := TEMPLATE.read_text(encoding='utf-8')))

if __name__ == '__main__':
    main()
