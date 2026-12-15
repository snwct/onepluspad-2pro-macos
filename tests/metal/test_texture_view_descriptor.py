# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the production texture view and external-storage entry points."""
from pathlib import Path
import subprocess
import sys

from submit_frontend import NATIVE_METAL, between, frontend_source


out, sdk = map(Path, sys.argv[1:])
source = frontend_source()
texture = between(source, '@implementation NBTexture {', '\n@end')
(out / 'view_formats.inc').write_text(
    between(source, 'static bool isPvrtc(', 'struct PvrtcColor') +
    between(source, 'static uint64_t packedSwizzle(', 'static bool textureDescriptor(')
)
(out / 'view_methods.inc').write_text(
    between(texture, '- (MTLPixelFormat)pixelFormat ', '- (NSUInteger)width ') +
    between(texture, '- (IOSurfaceRef)iosurface ', '- (NSUInteger)rotation ') +
    between(texture, '- (id<MTLTexture>)view:', '- (void)replaceRegion:')
)
(out / 'view_external.inc').write_text(
    between(source, 'static NBTexture *textureOnBuffer(', '// myron:') +
    '@implementation NBBuffer (LinearTexture)\n' +
    between(source, '- (id<MTLTexture>)newLinearTextureWithDescriptor:', '\n@end') +
    '\n@end\n@implementation SurfaceFactory\n' +
    between(source, '- (id<MTLTexture>)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:', ' // Where the runtime reads') +
    ' ++surfaceImports; return nil;\n}\n@end\n'
)
exe = out / 'texture-view'
subprocess.run(['xcrun', 'clang++', '-isysroot', sdk, '-std=c++17', '-fobjc-arc', '-Wall', '-Wextra', '-Werror',
                '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', out, '-I', NATIVE_METAL,
                'tests/metal/test_texture_view_descriptor.mm', '-framework', 'Foundation', '-framework', 'Metal',
                '-framework', 'IOSurface', '-o', exe], check=True)
subprocess.run([exe], check=True)
