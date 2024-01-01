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

# The devfreq nodes exist even when their hardware monitors fail to probe.
configure_monitor() {
    node=/sys/devices/platform/soc/soc:qcom,$1/devfreq/soc:qcom,$1
    governor=$2
    [ -r "$node/available_governors" ] || return 0
    read -r governors < "$node/available_governors" || return
    case " $governors " in
        *" $governor "*)
            echo "$governor" > "$node/governor" || return
            [ "$1" = l3-cdsp ] && return 0
            echo 10 > "$node/polling_interval"
            if [ "$governor" = mem_latency ]; then
                echo 400 > "$node/mem_latency/ratio_ceil"
            fi
            ;;
    esac
}

for cpu in 0 6; do
    configure_monitor "mincpu${cpu}bw" compute
    configure_monitor "memlat-cpu$cpu" mem_latency
    configure_monitor "l3-cpu$cpu" mem_latency
done
configure_monitor l3-cdsp userspace
configure_monitor l3-cdsp cdspl3
