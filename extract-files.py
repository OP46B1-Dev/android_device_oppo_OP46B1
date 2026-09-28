#!/usr/bin/env -S PYTHONPATH=../../../tools/extract-utils python3
#
# SPDX-FileCopyrightText: 2024 The LineageOS Project
# SPDX-License-Identifier: Apache-2.0
#

from extract_utils.file import File
from extract_utils.fixups_blob import (
    BlobFixupCtx,
    blob_fixup,
    blob_fixups_user_type,
)
from extract_utils.fixups_lib import (
    lib_fixup_remove,
    lib_fixups,
    lib_fixups_user_type,
)
from extract_utils.main import (
    ExtractUtils,
    ExtractUtilsModule,
)

namespace_imports = [
    'device/oppo/OP46B1',
    'hardware/qcom-caf/sm8250',
    'hardware/qcom-caf/wlan',
    'vendor/qcom/opensource/commonsys/display',
    'vendor/qcom/opensource/commonsys-intf/display',
    'vendor/qcom/opensource/dataservices',
    'vendor/qcom/opensource/display',
]


def lib_fixup_vendor_suffix(lib: str, partition: str, *args, **kwargs):
    return f'{lib}_{partition}' if partition == 'vendor' else None


lib_fixups: lib_fixups_user_type = {
    **lib_fixups,
    (
        'com.qualcomm.qti.dpm.api@1.0',
        'com.qualcomm.qti.imscmservice@1.0',
        'com.qualcomm.qti.imscmservice@2.0',
        'com.qualcomm.qti.imscmservice@2.1',
        'com.qualcomm.qti.imscmservice@2.2',
        'com.qualcomm.qti.uceservice@2.0',
        'com.qualcomm.qti.uceservice@2.1',
        'com.qualcomm.qti.uceservice@2.2',
        'libmmosal',
        'vendor.qti.hardware.alarm@1.0',
        'vendor.qti.hardware.fm@1.0',
        'vendor.qti.hardware.radio.am@1.0',
        'vendor.qti.hardware.radio.ims@1.0',
        'vendor.qti.hardware.radio.ims@1.1',
        'vendor.qti.hardware.radio.ims@1.2',
        'vendor.qti.hardware.radio.ims@1.3',
        'vendor.qti.hardware.radio.ims@1.4',
        'vendor.qti.hardware.wifidisplaysession@1.0',
        'vendor.qti.ims.callinfo@1.0',
        'vendor.qti.ims.rcsconfig@1.0',
        'vendor.qti.imsrtpservice@3.0',
    ): lib_fixup_vendor_suffix,
}

blob_fixups: blob_fixups_user_type = {
    (
        'odm/lib64/mediadrm/libwvdrmengine.so',
        'odm/lib64/libwvhidl.so'
    ): blob_fixup()
        .add_needed('libcrypto_shim.so'),
    (
        'odm/bin/hw/vendor.oplus.hardware.biometrics.fingerprint@2.1-service',
        'odm/lib64/libgf_hal_G2.so',
        'odm/lib64/libgf_hal_G3.so',
        'odm/lib64/libgf_hal_G5.so',
        'odm/lib64/libgf_hal_G6.so'
    ): blob_fixup()
        .binary_regex_replace(
            b'odm/vendor/firmware',
            b'odm/firmware\x00\x00\x00\x00\x00\x00\x00'
        ),
    'system/framework/WfdCommon.jar': blob_fixup()
        .apktool_patch('blob-patches/WfdCommon.patch'),
    'system_ext/lib64/lib-imsvideocodec.so': blob_fixup()
        .add_needed('libgui_shim.so'),
    'system_ext/lib64/libwfdservice.so': blob_fixup()
        .replace_needed(
            'android.media.audio.common.types-V4-cpp.so',
            'android.media.audio.common.types-V5-cpp.so'
        ),
    'vendor/etc/qdcm_calib_data_oppo18081samsung_ams641rw01_1080_2340_cmd_mode_dsi_panel.xml': blob_fixup()
        .patch_file('blob-patches/qdcm.py'),
    'vendor/lib/libqcodec2_utils.so': blob_fixup()
        .patch_file('blob-patches/libqcodec2_utils.py'),
    'vendor/lib64/hw/android.hardware.bluetooth@1.0-impl-qti.so': blob_fixup()
        # GENI UART PM ioctls moved in 4.19. Update both the callers (w1)
        # and the ClockOperation dispatch comparisons (w8/w9).
        # TIOCPMGET: 0x5441 -> 0x544d
        .binary_regex_replace(rb'\x21\x88\x8a\x52', b'\xa1\x89\x8a\x52')
        .binary_regex_replace(rb'\x28\x88\x8a\x52', b'\xa8\x89\x8a\x52')
        # TIOCPMPUT: 0x5442 -> 0x544e
        .binary_regex_replace(rb'\x41\x88\x8a\x52', b'\xc1\x89\x8a\x52')
        .binary_regex_replace(rb'\x48\x88\x8a\x52', b'\xc8\x89\x8a\x52')
        # TIOCPMACT: 0x5443 -> 0x544f
        .binary_regex_replace(rb'\x61\x88\x8a\x52', b'\xe1\x89\x8a\x52')
        .binary_regex_replace(rb'\x69\x88\x8a\x52', b'\xe9\x89\x8a\x52'),
    'vendor/lib64/hw/camera.qcom.so': blob_fixup()
        .add_needed('liboplus_camera_shim.so')
        .clear_symbol_version('ioctl')
        .clear_symbol_version('close')
        .binary_regex_replace(b'\x00ioctl\x00pipe\x00', b'\x00camio\x00pipe\x00')
        .binary_regex_replace(b'\x00close\x00dlclose\x00', b'\x00camcl\x00dlclose\x00')
        .sig_replace(
            'E0 5F 00 F9 E8 5F 40 F9 48 0C 00 B4', # cbz x8, 0x2be638
            'E0 5F 00 F9 E8 5F 40 F9 28 36 00 B4'  # cbz x8, 0x2beb74
        )
        .sig_replace(
            'E8 DF 40 B9 E8 EF 00 B9 01 00 00 14', # ldr w8, [sp, #0xdc]
            '08 00 80 52 E8 EF 00 B9 01 00 00 14'  # mov w8, #0x0
        )
        .sig_replace(
            'E0 4B 00 F9 E8 4B 40 F9 C8 0C 00 B4', # cbz x8, 0x2c5f14
            'E0 4B 00 F9 E8 4B 40 F9 E8 0D 00 B4'  # cbz x8, 0x2c5f38
        ),
    'vendor/lib64/libcvface_api.so': blob_fixup()
        .sig_replace(
            'C2 FF FF 17 80 01 80 12 C0 FF FF 17', # mov w0, #-0xd
            'C2 FF FF 17 00 00 80 52 C0 FF FF 17'  # mov w0, #0x0
        ),
    'vendor/lib64/libarcsoft_super_night_raw.so': blob_fixup()
        .clear_symbol_version('remote_register_buf'),
    'vendor/lib64/libdpps.so': blob_fixup()
        .replace_needed('libtinyxml2.so', 'libtinyxml2-v34.so'),
    'vendor/lib64/libhvx_proxy_stub.so': blob_fixup()
        .clear_symbol_version('remote_handle64_close')
        .clear_symbol_version('remote_handle64_invoke')
        .clear_symbol_version('remote_handle64_open')
        .clear_symbol_version('remote_register_dma_handle')
        .clear_symbol_version('remote_register_dma_handle_attr'),
    'vendor/lib64/libvidhance.so': blob_fixup()
        .add_needed('libcomparetf2_shim.so'),
    'vendor/lib64/sensors.ssc.so': blob_fixup()
        .binary_regex_replace(
            b'qti.sensor.wise_light',
            b'android.sensor.light\x00'
        )
        .sig_replace(
            'F9 69 CA 84 52 49 3F A0 72', # mov w9, #0x1fa2653
            'F9 A9 00 80 52 09 00 A0 72'  # mov w9, #5
        ),
}  # fmt: skip

module = ExtractUtilsModule(
    'OP46B1',
    'oppo',
    blob_fixups=blob_fixups,
    lib_fixups=lib_fixups,
    namespace_imports=namespace_imports,
)

if __name__ == '__main__':
    utils = ExtractUtils.device(module)
    utils.run()
