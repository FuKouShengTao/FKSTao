# 启动中文 PLE 模型训练（RTX 3050 4GB 参数）
# 用法: powershell -File tools\run_train_zh.ps1 [-Steps 4000] [-SeqLen 256] [-Batch 32]
param(
  [int]$Steps = 4000,
  [int]$SeqLen = 256,
  [int]$Batch = 32,
  [int]$TargetCore = 1500000,
  [string]$Tag = 'zh'
)

$ErrorActionPreference = 'Stop'
$root = 'D:\esp32\.tmp\up\esp32-ai-main'
$py = 'D:\esp32\.venv-train\Scripts\python.exe'
$log = "D:\esp32\.tmp\train-$Tag.log"

if (-not (Test-Path $py)) { throw "训练环境不存在: $py" }
if (-not (Test-Path "$root\data\tinystories\vocab-4096\train.bin")) {
  throw "训练数据还没准备好（先跑 tools/prepare_zh_train.py）"
}

# 上游 train.py 在同目录 import model，需要把 src 和 research\tinystories 放进 PYTHONPATH
$env:PYTHONPATH = "$root\src;$root\research\tinystories"
$env:PYTHONIOENCODING = 'utf-8'
$env:PYTHONUTF8 = '1'
# 4GB 显存：开启更省的分段执行，避免碎片化 OOM
$env:PYTORCH_CUDA_ALLOC_CONF = 'max_split_size_mb:128'

Push-Location $root
try {
  Write-Host "== 训练 PLE (vocab=4096, steps=$Steps, seq=$SeqLen, batch=$Batch) =="
  Write-Host "   日志: $log"
  & $py -u -m research.tinystories.train `
      --arm ple --vocab 4096 `
      --steps $Steps --seq-len $SeqLen --batch-size $Batch `
      --target-core $TargetCore --tag $Tag 2>&1 | Tee-Object -FilePath $log
} finally {
  Pop-Location
}
