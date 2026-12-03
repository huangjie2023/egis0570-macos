#!/bin/bash
# 指纹阈值标定工具
#   同指组 = out/r00_i1..5.pgm（已采集）
#   异指组 = samples/<名称>/r00_i1..5.pgm（用 collect 采集）
set -e
BASE="$(cd "$(dirname "$0")" && pwd)"
ENROLL="$BASE/build/enroll"
SAMPLES="$BASE/samples"

usage() {
    cat <<'EOF'
用法:
  ./threshold-test.sh collect <名称>   采一根未录入手指的样本到 samples/<名称>/
  ./threshold-test.sh report           全矩阵比对，输出同指/异指分布与阈值建议

流程:
  1. 现有 out/r00_i*.pgm 是同指组（5 张）
  2. 对每根其他手指跑一次 collect，例如 collect middle / collect index
  3. 跑 report 看分布，按建议改 fpcd.c 里的 FPC_THRESHOLD
EOF
}

# 样本可能落在 <dir>/r00_iN.pgm 或 <dir>/out/r00_iN.pgm
sample_file() {
    if [ -f "$1/r00_i$2.pgm" ]; then echo "$1/r00_i$2.pgm"
    elif [ -f "$1/out/r00_i$2.pgm" ]; then echo "$1/out/r00_i$2.pgm"
    else echo ""
    fi
}

# 解析 enroll compare 输出，打印: 内点 NCC 综合分
parse_compare() {
    "$ENROLL" compare "$1" "$2" 2>/dev/null | awk '
    /RANSAC 内点/ { for (i=1; i<=NF; i++) if ($i=="=") inl=$(i+1)+0 }
    /NCC 平移/    { for (i=1; i<=NF; i++) if ($i=="=") ncc=$(i+1)+0 }
    END {
        r = inl/12; if (r>1) r=1
        n = ncc>0 ? ncc : 0
        printf "%d %.3f %.3f\n", inl, ncc, 0.45*r + 0.55*n
    }'
}

mode="$1"
case "$mode" in
collect)
    name="$2"
    [ -n "$name" ] || { usage; exit 1; }
    dir="$SAMPLES/$name"
    mkdir -p "$dir"
    echo "=== 采集异指样本: $name ==="
    echo "请换一根【未录入】的手指，按提示按压 5 次"
    echo "样本存到 ${dir}/out/，不会覆盖 out/ 里的同指样本"
    echo
    read -r -p "准备好了按回车..." _
    ( cd "$dir" && "$BASE/capture" 1 )
    echo "完成: ${dir}/out/r00_i1.pgm ... r00_i5.pgm"
    ;;

report)
    [ -x "$ENROLL" ] || { echo "缺少 $ENROLL，先跑 build-stack.sh"; exit 1; }
    same_inl=""; same_ncc=""; same_score=""
    diff_inl=""; diff_ncc=""; diff_score=""
    n_same=0; n_diff=0

    echo "=== 同指组 (out/) 两两比对 ==="
    for a in 1 2 3 4; do
        for b in $(seq $((a+1)) 5); do
            read -r inl ncc score <<< "$(parse_compare "$BASE/out/r00_i$a.pgm" "$BASE/out/r00_i$b.pgm")"
            printf "  i%d vs i%d: 内点=%2d NCC=%.3f 综合=%.3f\n" "$a" "$b" "$inl" "$ncc" "$score"
            same_inl="$same_inl $inl"; same_ncc="$same_ncc $ncc"; same_score="$same_score $score"
            n_same=$((n_same+1))
        done
    done

    echo
    echo "=== 异指组 (samples/) 与同指组比对 ==="
    found=0
    for d in "$SAMPLES"/*; do
        [ -d "$d" ] || continue
        [ -n "$(sample_file "$d" 1)" ] || continue
        found=1
        echo "-- $(basename "$d") --"
        for n in 1 2 3 4 5; do
            sf=$(sample_file "$d" "$n")
            [ -n "$sf" ] || continue
            for m in 1 2 3 4 5; do
                read -r inl ncc score <<< "$(parse_compare "$sf" "$BASE/out/r00_i$m.pgm")"
                printf "  i%d vs 同指i%d: 内点=%2d NCC=%.3f 综合=%.3f\n" "$n" "$m" "$inl" "$ncc" "$score"
                diff_inl="$diff_inl $inl"; diff_ncc="$diff_ncc $ncc"; diff_score="$diff_score $score"
                n_diff=$((n_diff+1))
            done
        done
    done

    if [ "$found" -eq 0 ]; then
        echo "  （无异指样本。先跑: ./threshold-test.sh collect <名称>）"
    fi

    echo
    echo "=== 统计 ==="
    stats() {
        echo "$1" | tr ' ' '\n' | grep -v '^$' | sort -n | awk -v label="$2" '
        NR==1 { min=$1 } { max=$1; sum+=$1; arr[NR]=$1 }
        END {
            if (NR==0) printf "%-12s 无数据\n", label
            else {
                med=arr[int((NR+1)/2)]
                printf "%-12s n=%3d  min=%.3f  中位=%.3f  max=%.3f\n", label, NR, min, med, max
            }
        }'
    }
    stats "$same_inl"   "同指内点"
    stats "$same_ncc"   "同指NCC"
    stats "$same_score" "同指综合"
    if [ "$n_diff" -gt 0 ]; then
        stats "$diff_inl"   "异指内点"
        stats "$diff_ncc"   "异指NCC"
        stats "$diff_score" "异指综合"
        echo
        echo "=== 阈值建议 ==="
        echo "综合分阈值应落在 [同指综合min, 异指综合max] 之间；"
        echo "若两区间重叠，说明当前 0.45×RANSAC + 0.55×NCC 权重需要调整"
        echo "（同指内点波动大时，建议降低 RANSAC 权重至 0.2，NCC 提至 0.8）"
    fi
    ;;

*)
    usage
    exit 1
    ;;
esac
