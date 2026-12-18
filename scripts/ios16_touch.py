"""Emit only TouchCom sources; lifecycle wiring belongs to the profile composer."""
import difflib
from ios16_sources import source_path, kernel_source


def touch_patch(profile, repository):
    patch = ''
    for name in ('divo_touch.c', 'divo_touch_report.h', 'divo_touch_wire.h', 'divo_touch_gpio.h'):
        data = kernel_source(source_path(repository, name).read_text())
        patch += ''.join(difflib.unified_diff([], data.splitlines(True),
                        fromfile='/dev/null', tofile='b/bsd/dev/' + name))
    (profile / '0069-divo-touch.patch').write_text(patch, encoding='utf-8', newline='\n')
