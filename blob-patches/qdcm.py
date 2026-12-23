# SPDX-License-Identifier: Apache-2.0

import re
from pathlib import Path

from extract_utils.fixups_blob import BlobFixupCtx, File


# HWC indexes modes by gamut, dynamic range and intent. Give the alternate
# profiles vendor intents so they cannot replace the factory colorimetric modes.
RENDER_INTENTS = {
    '18097_V1_20181218': 0,
    'hal_native_identity': 0,
    'hal_hdr': 0,
    'SDR': 0,
    'SRGB_SDR': 256,
    'HDR_P3_standard': 257,
    'HDR_P3_netflix': 258,
    'HDR_P3_amazon': 259,
}


def blob_fixup(ctx: BlobFixupCtx, file: File, file_path: str, *args, **kwargs):
    def add_intent(match):
        tag, name = match.groups()
        if ' RenderIntent=' in tag:
            return tag
        return f'{tag} RenderIntent="{RENDER_INTENTS[name]}"'

    path = Path(file_path)
    xml = path.read_text()
    path.write_text(re.sub(r'(<Mode [^>]* Name="([^"]+)"[^>]*)', add_intent, xml))
