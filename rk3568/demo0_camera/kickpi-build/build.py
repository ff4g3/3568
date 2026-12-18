"""K1 MINI Ubuntu 20.04 ARM64 板端编译。只解包开发文件，沿用系统动态库。"""
import hashlib
import os
from pathlib import Path
import subprocess
import sys

here = Path(__file__).resolve().parent
root = here.parent
deb = here / 'base-dev.deb'
build = root / 'build-kickpi'
local = build / 'gst-dev'
lib = Path('/usr/lib/aarch64-linux-gnu')

def run(*args):
    subprocess.run(list(map(str, args)), check=True)

def main():
    # 1. 限定当前板卡环境，避免把开发文件用于其他版本的系统。
    if hashlib.sha256(deb.read_bytes()).hexdigest() != '772ea3a6b7351a4feecaf52d651df4c2fe95d5c2d7736c52c75e068ee389d0aa':
        sys.exit('开发包校验失败，请重新传输 kickpi-build 整个目录。')
    run('pkg-config', '--print-errors', '--exists', 'gstreamer-1.0 = 1.18.5', 'gstreamer-base-1.0', 'Qt5Widgets')
    # 2. 只提取文件到构建目录，不安装 deb，不执行安装脚本。
    local.mkdir(parents=True, exist_ok=True)
    run('dpkg-deb', '-x', deb, local)
    pc = local / 'pkgconfig'
    pc.mkdir(exist_ok=True)
    for name in ('app', 'video', 'allocators'):
        # 3. 为链接器提供 .so 名称，实际引用厂商已经安装的 .so.0。
        so = 'libgst' + name + '-1.0.so'
        runtime = lib / (so + '.0')
        if not runtime.is_file():
            sys.exit('未找到板端运行库 ' + str(runtime))
        link = local / so
        if link.is_symlink():
            link.unlink()
        link.symlink_to(runtime)
        filename = 'gstreamer-' + name + '-1.0.pc'
        data = (local / lib.relative_to('/') / 'pkgconfig' / filename).read_text()
        # 只为本工程的动态链接生成配置，不依赖静态链接用的 ORC 开发文件。
        data = data.replace('prefix=/usr\n', 'prefix=${pcfiledir}/..\n')
        data = data.replace('libdir=${prefix}/lib/aarch64-linux-gnu', 'libdir=${prefix}')
        data = data.replace('includedir=${prefix}/include/', 'includedir=${prefix}/usr/include/')
        if name == 'video':
            data = data.replace('Requires.private: orc-0.4\n', '')
        (pc / filename).write_text(data)
    # 4. 仅当前进程和子进程使用这些配置，退出后不影响其他工程。
    os.environ['PKG_CONFIG_PATH'] = str(pc) + (':' + os.environ['PKG_CONFIG_PATH'] if os.getenv('PKG_CONFIG_PATH') else '')
    run('pkg-config', '--modversion', 'gstreamer-app-1.0', 'gstreamer-video-1.0', 'gstreamer-allocators-1.0')
    run('cmake', '-S', root, '-B', build)
    run('cmake', '--build', build, '-j2')
    print('编译完成', build / 'demo0_qt')

if __name__ == '__main__':
    try:
        main()
    except (OSError, subprocess.CalledProcessError) as exc:
        sys.exit(str(exc))
