# -*- mode: python ; coding: utf-8 -*-
"""
storylab.spec — 把 PC 调参台打成单文件 exe。

要点（torch 打包踩坑）：
  · torch 大量子模块是运行时动态 import 的，PyInstaller 静态分析抓不全 →
    显式 hiddenimports 列出常见的；漏了就是 exe 一跑就 ModuleNotFoundError。
  · 模型权重/分词器/model.py 必须作为【数据】带进去（onedir/onefile 都会解到
    _MEIPASS），程序里用 sys._MEIPASS 定位，不能再用 __file__ 同目录。
  · torch 体积巨大（~2GB），onefile 每次启动都要解压到临时目录 → 慢。
    所以默认用 onedir（启动快）；想要单文件再改 EXE(... onefile)。
"""
import os
from PyInstaller.utils.hooks import collect_submodules

# spec 由 `pyinstaller storylab.spec` 在 labs/storylab 目录下执行，cwd 即工程根
ROOT = os.getcwd()

datas = [
    (os.path.join(ROOT, 'tokenizer.json'), '.'),
    (os.path.join(ROOT, 'model.py'), '.'),
    (os.path.join(ROOT, 'ckpts'), 'ckpts'),
]

# 只收 torch/tokenizers 的子模块，别用空手道式的全量收集之外的额外大件
hidden = []
hidden += collect_submodules('torch')
hidden += collect_submodules('tokenizers')
hidden += ['tkinter', 'tkinter.ttk', 'tkinter.scrolledtext']

a = Analysis(
    ['storylab.py'],
    pathex=[ROOT],
    binaries=[],
    datas=datas,
    hiddenimports=hidden,
    hookspath=[],
    runtime_hooks=[],
    # 【别把 torch 的子模块塞进 excludes】
    # 踩过：把 'torch.distributed' 排除掉后，torch/_jit_internal.py 在模块级就
    # `import torch.distributed`，于是整条 import torch 链直接
    # ModuleNotFoundError 崩掉；而 console=False 时它表现为弹窗卡死，很难查。
    # torch 内部耦合很深，只排除**确实不相干的外部件**，不碰它自己的子模块。
    excludes=[
        'matplotlib', 'scipy', 'pandas', 'IPython', 'notebook', 'pytest',
        'tensorboard', 'torchvision', 'torchaudio', 'onnx', 'onnxruntime',
        'cv2', 'PyQt5', 'PySide2', 'wx',
    ],
    noarchive=False,
)

# ---- 干掉 CUDA 那一坨 DLL（cu121 约 2.5GB）----------------------------------
# 本工具是纯 CPU 推理。torch 的 CUDA 运行库只在 torch.cuda.* 时才加载，CPU 路径
# 不需要它们；但 PyInstaller 会把 torch/lib 下的 dll 全收进来。
# 不过滤的话 dist 会到 3.6GB，过滤后应降到 1GB 以内。
_CUDA_PAT = ('cuda', 'cudnn', 'cublas', 'cufft', 'curand', 'cusolver',
             'cusparse', 'nccl', 'nvrtc', 'nvtoolsext', 'c10_cuda', 'torch_cuda')


def _keep(entry):
    name = entry[0].replace('\\', '/').lower()
    if '/torch/lib/' not in name and not name.startswith('torch/lib/'):
        return True
    return not any(k in name for k in _CUDA_PAT)


a.binaries = [e for e in a.binaries if _keep(e)]

pyz = PYZ(a.pure)

exe = EXE(
    pyz, a.scripts, [],
    exclude_binaries=True,
    name='FKSTao-StoryLab',
    debug=False,
    strip=False,
    upx=False,
    # console=True：保留控制台窗口。
    # 试过 console=False（不弹黑窗），但 PyInstaller 窗口模式把 sys.stdout/stderr
    # 置 None，torch 在 import 阶段写警告就挂住（加了 stdio 兜底仍未解决，
    # 表现是进程活着却一行日志都不落）。对本工具而言控制台是加分项：
    # 报错看得见、--selftest 能直接在命令行跑。
    console=True,
)
coll = COLLECT(
    exe, a.binaries, a.datas,
    strip=False, upx=False,
    name='FKSTao-StoryLab',
)
