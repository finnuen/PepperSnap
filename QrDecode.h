#pragma once

#include <string>

// ---------------------------------------------------------------------------
// QR code reading
//
// Windows can read text out of an image (Windows.Media.Ocr) but not a QR code:
// the barcode support it ships is bound to a camera device, and the Snipping
// Tool's own QR detection lives inside that app. So the decoder is ours, in
// QrDecode.cpp, and like WebPEncode.cpp it knows nothing about the rest of the
// app - it takes pixels and returns a string, which is what makes it testable
// without a window (see tests/run-selftest.ps1).
// ---------------------------------------------------------------------------

// Scans a BGRA bitmap for a QR code and decodes its payload as UTF-8.
//
// Returns true only when the whole symbol validates: format information, mask
// and every data block's Reed-Solomon check. False therefore means "there is no
// QR code here, or none this can read", and the caller goes on to treat the
// bitmap as ordinary text. That strictness is the point - a half-recognised
// grid that returned garbage would replace a working OCR result with nonsense.
bool DecodeQrFromBgra(const unsigned char* bgra, int width, int height,
                      std::string& payloadUtf8);
