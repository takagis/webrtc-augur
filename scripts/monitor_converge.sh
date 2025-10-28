#!/bin/bash
# Converge 多路径传输实时监控脚本

echo "=================================================="
echo "   Converge 多路径视频传输 - 实时监控工具"
echo "=================================================="
echo ""

# 颜色定义
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
BLUE='\033[0;34m'
CYAN='\033[0;36m'
NC='\033[0m' # No Color

# 检查 adb 是否可用
if ! command -v adb &> /dev/null; then
    echo -e "${RED}错误: 未找到 adb 命令${NC}"
    echo "请安装 Android SDK Platform-Tools"
    exit 1
fi

# 检查设备连接
DEVICES=$(adb devices | grep -w "device" | wc -l)
if [ "$DEVICES" -eq 0 ]; then
    echo -e "${RED}错误: 未检测到 Android 设备${NC}"
    echo "请连接设备并启用 USB 调试"
    exit 1
fi

echo -e "${GREEN}✓ 检测到 Android 设备${NC}"
echo ""

# 菜单选项
echo "请选择监控模式："
echo ""
echo "  ${CYAN}1)${NC} 完整模式 - 查看所有 Converge 日志（推荐）"
echo "  ${CYAN}2)${NC} RTP 模式 - 只看 RTP 多路径扩展"
echo "  ${CYAN}3)${NC} RTCP 模式 - 只看 RTCP 反馈和统计"
echo "  ${CYAN}4)${NC} QoE 模式 - 只看 QoE 反馈"
echo "  ${CYAN}5)${NC} 路径对比 - 对比不同路径的表现"
echo "  ${CYAN}6)${NC} 统计模式 - 实时统计各路径包数"
echo ""
read -p "请输入选项 [1-6]: " mode

echo ""
echo "=================================================="

case $mode in
    1)
        echo -e "${YELLOW}完整模式：监控所有 Converge 日志${NC}"
        echo "=================================================="
        echo ""
        adb logcat -c  # 清除旧日志
        adb logcat | grep --line-buffered -E "\[Converge" | while IFS= read -r line; do
            if [[ $line == *"[Converge-TX]"* ]]; then
                echo -e "${GREEN}$line${NC}"
            elif [[ $line == *"[Converge-RX]"* ]]; then
                echo -e "${BLUE}$line${NC}"
            elif [[ $line == *"WARNING"* ]] || [[ $line == *"ERROR"* ]]; then
                echo -e "${RED}$line${NC}"
            else
                echo "$line"
            fi
        done
        ;;
    
    2)
        echo -e "${YELLOW}RTP 模式：监控 RTP 多路径扩展${NC}"
        echo "=================================================="
        echo ""
        adb logcat -c
        adb logcat | grep --line-buffered -E "\[Converge-(TX|RX)\].*MultiPath extension" | while IFS= read -r line; do
            if [[ $line == *"PathID=0"* ]]; then
                echo -e "${GREEN}[WiFi]   $line${NC}"
            elif [[ $line == *"PathID=1"* ]]; then
                echo -e "${CYAN}[4G/5G]  $line${NC}"
            else
                echo "$line"
            fi
        done
        ;;
    
    3)
        echo -e "${YELLOW}RTCP 模式：监控 RTCP 反馈和统计${NC}"
        echo "=================================================="
        echo ""
        adb logcat -c
        adb logcat | grep --line-buffered -E "MultiPathReportBlock" | while IFS= read -r line; do
            if [[ $line == *"PathID=0"* ]]; then
                echo -e "${GREEN}[WiFi]   $line${NC}"
            elif [[ $line == *"PathID=1"* ]]; then
                echo -e "${CYAN}[4G/5G]  $line${NC}"
            else
                echo "$line"
            fi
        done
        ;;
    
    4)
        echo -e "${YELLOW}QoE 模式：监控 QoE 反馈${NC}"
        echo "=================================================="
        echo ""
        adb logcat -c
        adb logcat | grep --line-buffered -E "QoE feedback" | while IFS= read -r line; do
            if [[ $line == *"Alpha=-"* ]]; then
                echo -e "${RED}[性能差] $line${NC}"
            elif [[ $line == *"Alpha=0"* ]]; then
                echo -e "${YELLOW}[平衡]   $line${NC}"
            else
                echo -e "${GREEN}[性能好] $line${NC}"
            fi
        done
        ;;
    
    5)
        echo -e "${YELLOW}路径对比模式：对比不同路径的表现${NC}"
        echo "=================================================="
        echo ""
        echo "正在收集数据（30秒）..."
        echo ""
        
        # 收集30秒数据
        adb logcat -c
        timeout 30s adb logcat | grep -E "MultiPathReportBlock" > /tmp/converge_stats.log
        
        # 分析数据
        echo "统计结果："
        echo "----------"
        
        # WiFi (PathID=0) 统计
        wifi_packets=$(grep "PathID=0" /tmp/converge_stats.log | wc -l)
        wifi_loss=$(grep "PathID=0" /tmp/converge_stats.log | grep -oP "FractionLost=\K\d+" | awk '{sum+=$1; count++} END {if(count>0) print sum/count; else print 0}')
        wifi_jitter=$(grep "PathID=0" /tmp/converge_stats.log | grep -oP "Jitter=\K\d+" | awk '{sum+=$1; count++} END {if(count>0) print sum/count; else print 0}')
        
        # 4G (PathID=1) 统计
        mobile_packets=$(grep "PathID=1" /tmp/converge_stats.log | wc -l)
        mobile_loss=$(grep "PathID=1" /tmp/converge_stats.log | grep -oP "FractionLost=\K\d+" | awk '{sum+=$1; count++} END {if(count>0) print sum/count; else print 0}')
        mobile_jitter=$(grep "PathID=1" /tmp/converge_stats.log | grep -oP "Jitter=\K\d+" | awk '{sum+=$1; count++} END {if(count>0) print sum/count; else print 0}')
        
        echo -e "${GREEN}WiFi (PathID=0):${NC}"
        echo "  报告数: $wifi_packets"
        echo "  平均丢包率: $wifi_loss"
        echo "  平均抖动: $wifi_jitter"
        echo ""
        echo -e "${CYAN}4G/5G (PathID=1):${NC}"
        echo "  报告数: $mobile_packets"
        echo "  平均丢包率: $mobile_loss"
        echo "  平均抖动: $mobile_jitter"
        
        rm -f /tmp/converge_stats.log
        ;;
    
    6)
        echo -e "${YELLOW}统计模式：实时统计各路径包数${NC}"
        echo "=================================================="
        echo ""
        
        wifi_count=0
        mobile_count=0
        
        adb logcat -c
        adb logcat | grep --line-buffered -E "\[Converge-TX\].*Writing MultiPath extension" | while IFS= read -r line; do
            if [[ $line == *"PathID=0"* ]]; then
                ((wifi_count++))
                echo -ne "\r${GREEN}WiFi: $wifi_count${NC}  ${CYAN}4G/5G: $mobile_count${NC}  总计: $((wifi_count + mobile_count))"
            elif [[ $line == *"PathID=1"* ]]; then
                ((mobile_count++))
                echo -ne "\r${GREEN}WiFi: $wifi_count${NC}  ${CYAN}4G/5G: $mobile_count${NC}  总计: $((wifi_count + mobile_count))"
            fi
        done
        ;;
    
    *)
        echo -e "${RED}无效选项${NC}"
        exit 1
        ;;
esac

