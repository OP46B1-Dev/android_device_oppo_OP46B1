#! /vendor/bin/sh

# Copyright (c) 2012-2013, 2016-2020, The Linux Foundation. All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are met:
#     * Redistributions of source code must retain the above copyright
#       notice, this list of conditions and the following disclaimer.
#     * Redistributions in binary form must reproduce the above copyright
#       notice, this list of conditions and the following disclaimer in the
#       documentation and/or other materials provided with the distribution.
#     * Neither the name of The Linux Foundation nor
#       the names of its contributors may be used to endorse or promote
#       products derived from this software without specific prior written
#       permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
# AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
# IMPLIED WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
# NON-INFRINGEMENT ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT OWNER OR
# CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
# EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
# PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
# OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
# WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
# OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF
# ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#

#ifdef VENDOR_EDIT
#/*Huacai.Zhou@Tech.Kernel.MM, add oppo zram opt*/
function oppo_configure_zram_parameters() {
    MemTotalStr=`cat /proc/meminfo | grep MemTotal`
    MemTotal=${MemTotalStr:16:8}

    echo lz4 > /sys/block/zram0/comp_algorithm
    echo 160 > /proc/sys/vm/swappiness
    echo 60 > /proc/sys/vm/direct_swappiness
    echo 0 > /proc/sys/vm/page-cluster

    if [ -f /sys/block/zram0/disksize ]; then
        if [ -f /sys/block/zram0/use_dedup ]; then
            echo 1 > /sys/block/zram0/use_dedup
        fi

        if [ $MemTotal -le 524288 ]; then
            #config 384MB zramsize with ramsize 512MB
            echo 402653184 > /sys/block/zram0/disksize
        elif [ $MemTotal -le 1048576 ]; then
            #config 768MB zramsize with ramsize 1GB
            echo 805306368 > /sys/block/zram0/disksize
        elif [ $MemTotal -le 2097152 ]; then
            #config 1GB+256MB zramsize with ramsize 2GB
            echo lz4 > /sys/block/zram0/comp_algorithm
            echo 1342177280 > /sys/block/zram0/disksize
        elif [ $MemTotal -le 3145728 ]; then
            #config 1.9GB zramsize with ramsize 3GB
            echo 2040109466 > /sys/block/zram0/disksize
            #config 680M almk threshold with ramsize 3GB
            echo 174080 > /sys/module/lowmemorykiller/parameters/almk_totalram_threshold_pages
        elif [ $MemTotal -le 4194304 ]; then
            #config 2.5GB zram size with memory 4 GB
            echo 2684354560 > /sys/block/zram0/disksize
            #config 800M almk threshold with ramsize 4GB
            echo 204800 > /sys/module/lowmemorykiller/parameters/almk_totalram_threshold_pages
        elif [ $MemTotal -le 6291456 ]; then
            #config 3GB zram size with memory 6 GB
            echo 3221225472 > /sys/block/zram0/disksize
            #config 1G almk threshold with ramsize 6GB
            echo 262144 > /sys/module/lowmemorykiller/parameters/almk_totalram_threshold_pages
        else
            #config 4GB zram size with memory greater than 6GB
            echo 4294967296 > /sys/block/zram0/disksize
            #config 1.2G almk threshold with memory greater than 6GB
            echo 314572 > /sys/module/lowmemorykiller/parameters/almk_totalram_threshold_pages
        fi
        mkswap /dev/block/zram0
        swapon /dev/block/zram0 -p 32758
    fi
}
#endif /*VENDOR_EDIT*/

function configure_memory_parameters() {
    echo 100 > /proc/sys/vm/swappiness
    echo 1 > /proc/sys/vm/watermark_scale_factor
    oppo_configure_zram_parameters
}

configure_memory_parameters
echo 0 > /sys/module/lpm_levels/parameters/sleep_disabled

# Post-setup services
setprop vendor.post_boot.parsed 1
