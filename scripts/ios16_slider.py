"""Add the default-disabled Hall diagnostic worker to GUI kernels."""
from ios16_sources import source_path, kernel_source
import difflib


def slider_patch(profile, repository):
    patch = ''
    for name in ('divo_slider.c', 'divo_slider.h', 'divo_slider_pins.h'):
        data = kernel_source(source_path(repository, name).read_text())
        data = data.replace('#include <stddef.h>\n', '')
        patch += ''.join(difflib.unified_diff([], data.splitlines(True),
                        fromfile='/dev/null', tofile='b/bsd/dev/'+name))
    (profile/'0084-divo-alert-slider.patch').write_text(patch)
