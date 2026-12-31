// Asynchronous Discord-ready HDR PNG screenshots (BT.2020 PQ, ICC profile, no cICP).
#include "screenshot.h"

#include <objbase.h>
#include <wincodec.h>
#include <DirectXPackedVector.h>
#include <system_error>
#include <thread>

namespace wgc_itm {

std::atomic<int> ShotTestHooks::failThreadSpawns{0};
std::atomic<int> ShotTestHooks::failEncodeAt{0};
std::atomic<int> ShotTestHooks::collideAtMove{0};
std::atomic<int> ShotTestHooks::failRollback{0};
std::atomic<int> ShotTestHooks::failWriteFlush{0};
std::atomic<int> ShotTestHooks::failWorkerPostCommitAlloc{0};
std::atomic<void (*)(const std::wstring& vacatedTmpPath)> ShotTestHooks::onCollideBeforeRollback{nullptr};
std::atomic<void (*)(const std::wstring& failedTmpPath)> ShotTestHooks::onTempWriteFailed{nullptr};
std::vector<std::wstring> ShotTestHooks::lastStrandedNames;
std::vector<StrandedFileRecord> ShotTestHooks::lastStrandedFiles;
std::wstring ShotTestHooks::lastPublishedFinalPath;

namespace {

// zlib stream (level 9) of ReShade's "RGB_D65_202_Rel_PeQ" ICC profile (4,344 bytes inflated).
// See THIRD_PARTY_NOTICES.txt.
static const uint8_t kIccZlib[] = {
    0x78, 0xDA, 0xED, 0x98, 0x79, 0x58, 0x52, 0xE9, 0x1E, 0xC7, 0xDF, 0x6C, 0x71, 0x2A, 0xA7, 0x74,
    0x9A, 0xB9, 0x33, 0xD7, 0xAC, 0x9C, 0x54, 0x34, 0xD3, 0xC9, 0xB5, 0x45, 0xB3, 0xD2, 0x4A, 0xDB,
    0xA6, 0x08, 0xB3, 0xDC, 0x4D, 0x71, 0xBF, 0x69, 0x0A, 0x2A, 0x28, 0x9A, 0x47, 0x2B, 0x33, 0x4D,
    0x50, 0x01, 0x05, 0x13, 0x71, 0x03, 0xC5, 0xB4, 0x34, 0x37, 0xC0, 0xDC, 0x52, 0x5C, 0x20, 0xAC,
    0xC4, 0xCC, 0xA9, 0xA9, 0x3B, 0x65, 0xDA, 0x5E, 0x88, 0xB6, 0xDC, 0xDB, 0x18, 0x73, 0xC0, 0x69,
    0xC4, 0x7B, 0x7B, 0x9A, 0xE7, 0xB9, 0xCF, 0xFD, 0x6F, 0x3A, 0x7C, 0xCE, 0xF3, 0xFE, 0xF8, 0x7D,
    0x5F, 0x5E, 0xCE, 0xE7, 0x1C, 0xFE, 0x38, 0x07, 0x00, 0x34, 0xDF, 0x86, 0xE2, 0x8F, 0xE8, 0xCE,
    0xD9, 0x02, 0x40, 0x58, 0x78, 0x14, 0x06, 0xE5, 0xE4, 0xA0, 0xBB, 0xC7, 0xD7, 0x4F, 0x57, 0x7D,
    0x18, 0x68, 0x80, 0x59, 0x40, 0xB9, 0xF9, 0xA2, 0xB1, 0x11, 0xF6, 0x48, 0xE4, 0x1E, 0xF0, 0xF1,
    0x0D, 0x9E, 0xF5, 0x7A, 0x70, 0x6A, 0xAE, 0xC4, 0x54, 0xB1, 0xD6, 0xB2, 0xE8, 0x9D, 0x44, 0xED,
    0x89, 0xA6, 0x43, 0x6B, 0x17, 0xA6, 0xBD, 0xFC, 0xCE, 0xCC, 0xE4, 0x38, 0xF8, 0xF4, 0xB6, 0xC0,
    0x3F, 0x00, 0x8B, 0x86, 0xC7, 0x5F, 0xE1, 0x7D, 0x1B, 0x3A, 0x02, 0x13, 0x05, 0x2F, 0x09, 0x1F,
    0x0D, 0xD0, 0xC7, 0x45, 0x45, 0x28, 0x6A, 0x7F, 0xB8, 0xFE, 0x1A, 0x1D, 0xEC, 0x0B, 0x8F, 0xB3,
    0xF0, 0x70, 0x6D, 0x82, 0x0E, 0x41, 0x47, 0xC0, 0x75, 0x29, 0x5C, 0x6B, 0x60, 0x5C, 0xDD, 0xDC,
    0xE1, 0xBA, 0x5A, 0x31, 0x27, 0x68, 0xAA, 0xEE, 0x54, 0xD4, 0x7E, 0x53, 0xF5, 0x90, 0xA2, 0xB6,
    0xB7, 0x70, 0x30, 0x83, 0xEB, 0x67, 0x00, 0x2C, 0xBA, 0xE4, 0x60, 0x61, 0x0F, 0xD7, 0x9A, 0xE5,
    0x70, 0x1F, 0x19, 0x76, 0x24, 0x1A, 0x3D, 0xED, 0x00, 0x34, 0x02, 0xC2, 0x5D, 0x9C, 0xE1, 0x11,
    0x01, 0xEF, 0x3A, 0x00, 0x05, 0x9C, 0x80, 0x03, 0xF0, 0x01, 0xDB, 0xC0, 0x5A, 0x60, 0x0D, 0x8F,
    0x16, 0xC0, 0x0C, 0xDE, 0x7D, 0xE0, 0x7E, 0x00, 0x38, 0x02, 0x8F, 0x48, 0x78, 0xDC, 0x0F, 0x9F,
    0xB3, 0x8F, 0xAF, 0x31, 0x4F, 0xB9, 0xC6, 0x56, 0xF8, 0x05, 0x7F, 0x1B, 0x7C, 0x28, 0xBA, 0x53,
    0x53, 0xA6, 0xCF, 0x13, 0x36, 0xD0, 0xD2, 0x62, 0xEA, 0x53, 0x1A, 0xB0, 0xEB, 0xDC, 0x3B, 0x72,
    0xF9, 0xB8, 0x31, 0x00, 0xEA, 0xD9, 0x00, 0x4C, 0x66, 0xCA, 0xE5, 0xEF, 0x4A, 0xE4, 0xF2, 0xC9,
    0x12, 0x00, 0x66, 0xDF, 0x06, 0xA0, 0x2D, 0x69, 0xCA, 0x17, 0x80, 0xF9, 0x9A, 0x60, 0xD6, 0xF4,
    0x5A, 0x95, 0xC1, 0x00, 0x38, 0x1D, 0x95, 0xCB, 0xE5, 0xC9, 0xD3, 0x3D, 0xE3, 0x10, 0xB8, 0x3F,
    0x0C, 0xAF, 0x53, 0x35, 0xDD, 0xD3, 0x55, 0x07, 0x60, 0xE1, 0x79, 0x00, 0xAE, 0x2C, 0x09, 0x0B,
    0x8C, 0x32, 0x57, 0x74, 0x66, 0xCF, 0x9E, 0x0F, 0x3E, 0x5C, 0x5B, 0xD5, 0xAB, 0xF8, 0x5F, 0xEF,
    0x67, 0xA9, 0xCD, 0x9E, 0x33, 0x77, 0x9E, 0xFA, 0x17, 0xF3, 0x17, 0x2C, 0xD4, 0xF8, 0x72, 0xD1,
    0x62, 0x4D, 0xAD, 0xAF, 0x96, 0x7C, 0xFD, 0xCD, 0xDF, 0xBE, 0xFD, 0xEE, 0xEF, 0xDA, 0x4B, 0x75,
    0x96, 0x2D, 0x5F, 0xA1, 0xFB, 0xFD, 0x4A, 0x3D, 0x7D, 0x03, 0x84, 0xA1, 0xD1, 0x2A, 0xE3, 0xD5,
    0x26, 0xA6, 0x3F, 0xAC, 0x31, 0x33, 0xB7, 0xB0, 0xB4, 0xB2, 0x5E, 0xBB, 0x6E, 0xFD, 0x06, 0x1B,
    0xDB, 0x8D, 0x76, 0x9B, 0x36, 0x6F, 0xB1, 0x77, 0xD8, 0xBA, 0x6D, 0xBB, 0xA3, 0xD3, 0x8E, 0x9D,
    0xBB, 0x76, 0xEF, 0xF9, 0x71, 0xEF, 0x3E, 0xE4, 0x7E, 0x94, 0xF3, 0x01, 0x97, 0x83, 0x87, 0xE0,
    0x63, 0xF3, 0xF0, 0xF4, 0xF2, 0xF6, 0x39, 0xEC, 0xEB, 0x87, 0xF6, 0x0F, 0x08, 0x0C, 0x0A, 0x0E,
    0x09, 0xFD, 0xC7, 0x91, 0xB0, 0xF0, 0xA3, 0x11, 0x91, 0x18, 0x6C, 0x54, 0x74, 0x0C, 0x0E, 0x1F,
    0x1B, 0x47, 0x88, 0x4F, 0x38, 0x96, 0x08, 0x25, 0x25, 0x1F, 0x3F, 0x71, 0x32, 0xE5, 0x54, 0xEA,
    0xE9, 0xB4, 0xF4, 0x33, 0x19, 0x44, 0x52, 0x66, 0x56, 0x36, 0x99, 0x42, 0xCD, 0xC9, 0xA5, 0xD1,
    0xF3, 0xCE, 0xE6, 0x33, 0x0A, 0x98, 0x85, 0x45, 0xC5, 0x25, 0xA5, 0x2C, 0x76, 0x59, 0x39, 0xA7,
    0xE2, 0x5C, 0x65, 0xD5, 0xF9, 0x0B, 0xD5, 0x35, 0x17, 0x6B, 0xEB, 0xEA, 0x1B, 0x1A, 0xB9, 0x3C,
    0x7E, 0xD3, 0xA5, 0xE6, 0x96, 0xD6, 0xB6, 0xF6, 0xCB, 0x1D, 0x9D, 0x82, 0xAE, 0xEE, 0x9E, 0x5E,
    0xA1, 0xE8, 0x8A, 0xB8, 0xEF, 0xEA, 0xB5, 0xEB, 0xFD, 0x92, 0x81, 0x1B, 0x83, 0x37, 0x87, 0x7E,
    0xBA, 0x75, 0xFB, 0xE7, 0x3B, 0x77, 0xFF, 0xF9, 0xCB, 0xBD, 0xFB, 0xC3, 0x0F, 0x46, 0x46, 0x1F,
    0x3E, 0x7A, 0xFC, 0xE4, 0xE9, 0xB3, 0xE7, 0x2F, 0x5E, 0x4A, 0xC7, 0x64, 0xE3, 0x13, 0xAF, 0x5E,
    0xBF, 0x79, 0xFB, 0xAF, 0x7F, 0xBF, 0xFB, 0x75, 0xF2, 0xBD, 0xFC, 0xB3, 0xFF, 0x5F, 0xDC, 0x1F,
    0x82, 0x40, 0x52, 0x82, 0xDA, 0xA9, 0xA0, 0x05, 0x05, 0x4E, 0x7A, 0xF5, 0x06, 0x3B, 0x3A, 0xE7,
    0x05, 0x5C, 0xD0, 0x8E, 0x2C, 0x5F, 0x19, 0xC3, 0x42, 0xCC, 0x21, 0x24, 0xCF, 0x89, 0x4F, 0x9C,
    0x97, 0x1C, 0xB2, 0x88, 0xBE, 0xCB, 0xE0, 0xA2, 0xE1, 0xCE, 0x0E, 0x75, 0x38, 0xC2, 0x28, 0xA3,
    0xE5, 0xEE, 0xE4, 0x15, 0x1E, 0x99, 0xBA, 0x7E, 0x71, 0x06, 0x04, 0x37, 0x2B, 0x86, 0x39, 0x92,
    0xA7, 0x11, 0x5C, 0xA9, 0x83, 0x29, 0xD3, 0xC3, 0xB1, 0x10, 0xFB, 0xD6, 0x56, 0xEF, 0x5B, 0x57,
    0x89, 0xB4, 0xA5, 0xA1, 0xF6, 0xC4, 0xB8, 0x1E, 0xDD, 0x19, 0x7C, 0x56, 0x27, 0xB2, 0x64, 0x65,
    0x4C, 0xA9, 0x01, 0xBE, 0xD4, 0x90, 0xB8, 0x58, 0x4C, 0x5C, 0x2C, 0x24, 0x6A, 0x5D, 0x22, 0x69,
    0x33, 0xB3, 0xCC, 0x23, 0xA9, 0xFE, 0x36, 0x69, 0x44, 0x4B, 0x28, 0xDF, 0x84, 0x50, 0xB4, 0x4A,
    0x00, 0x1E, 0x08, 0xC0, 0xB0, 0x00, 0xFC, 0x2C, 0x00, 0x3D, 0x5D, 0xA0, 0xB4, 0x5B, 0x3B, 0xAC,
    0x3E, 0x7C, 0x5F, 0x5E, 0x9A, 0x5D, 0x0A, 0xDD, 0x6C, 0x44, 0xAF, 0x4E, 0x49, 0xED, 0x88, 0x5E,
    0xCD, 0x88, 0x7E, 0xC5, 0xA8, 0x11, 0xED, 0xA1, 0x45, 0x44, 0x27, 0xD6, 0x8D, 0x99, 0xB6, 0x45,
    0xBA, 0x9F, 0xFE, 0x01, 0x9A, 0x74, 0x7F, 0xAE, 0x14, 0x45, 0x95, 0x1E, 0x38, 0x23, 0xF3, 0xC0,
    0xF5, 0x44, 0x79, 0xCA, 0xDC, 0x28, 0x33, 0x70, 0x27, 0xCB, 0xDC, 0xB3, 0xC6, 0x3D, 0xD3, 0x5E,
    0xA1, 0x63, 0xD5, 0x4E, 0x24, 0xA9, 0x9D, 0x3C, 0x36, 0x27, 0x3D, 0x58, 0xA3, 0x68, 0x87, 0x7E,
    0x03, 0x62, 0x87, 0x40, 0xFD, 0x0F, 0xE5, 0xB9, 0x89, 0xC7, 0xE7, 0x42, 0x90, 0x7A, 0x4A, 0xA8,
    0x66, 0xFE, 0x6E, 0xC4, 0x45, 0x23, 0x55, 0xE5, 0x15, 0x3E, 0x14, 0xDD, 0xC3, 0x59, 0xDF, 0x07,
    0x11, 0x10, 0x09, 0xEE, 0xD6, 0x05, 0xE6, 0x48, 0xBE, 0x8A, 0xF2, 0x86, 0xEA, 0x7D, 0x36, 0x55,
    0xC8, 0x4D, 0x34, 0xD4, 0x5E, 0x9C, 0x5B, 0xC4, 0x4C, 0x65, 0x4D, 0x31, 0x51, 0x4B, 0x48, 0x5C,
    0xD2, 0x4C, 0x5A, 0xCA, 0xCC, 0xB2, 0xC0, 0xE4, 0x28, 0x95, 0x93, 0xF2, 0x4D, 0xE2, 0x3F, 0xA1,
    0x9C, 0xF7, 0xFF, 0x57, 0xFE, 0xB2, 0xE0, 0xF4, 0x22, 0x66, 0xCA, 0xE2, 0xE2, 0x88, 0x6F, 0x2B,
    0x90, 0xAB, 0x79, 0xAB, 0x77, 0x77, 0xCD, 0x0F, 0xAC, 0x5E, 0x8A, 0x29, 0xD7, 0x83, 0xBD, 0xB4,
    0xE8, 0xE9, 0x5A, 0x79, 0xA9, 0x4B, 0xF2, 0x31, 0x4B, 0x59, 0x28, 0xD3, 0x06, 0x93, 0x3D, 0x82,
    0xF9, 0x81, 0x17, 0x7E, 0x8F, 0x0C, 0xE3, 0xE9, 0x86, 0xF1, 0x39, 0x46, 0x10, 0x64, 0x7A, 0xC6,
    0x7B, 0x43, 0xA9, 0x95, 0x73, 0xD3, 0xA2, 0x90, 0x2A, 0x1D, 0xAC, 0x52, 0x19, 0xF5, 0xE3, 0x45,
    0xD4, 0xDE, 0x0B, 0xCE, 0xFB, 0xF3, 0x5C, 0x3C, 0x63, 0x3D, 0x70, 0xBB, 0x43, 0x0B, 0x96, 0x61,
    0x4A, 0xF5, 0x62, 0x4A, 0x11, 0xB0, 0x32, 0x49, 0xBB, 0x8F, 0xB4, 0x54, 0x44, 0xD2, 0x69, 0xCE,
    0xD4, 0x2F, 0xCC, 0x5E, 0x8F, 0xC9, 0x09, 0xB2, 0x4D, 0x27, 0xC1, 0xCA, 0xA6, 0x2A, 0xCA, 0x77,
    0x04, 0xA0, 0xB7, 0x6B, 0x56, 0x69, 0xF7, 0xB2, 0xF0, 0x86, 0xA3, 0xC8, 0x8F, 0x28, 0x1B, 0x9C,
    0xFB, 0xB4, 0xF2, 0x98, 0xCB, 0x9F, 0x2B, 0x9B, 0x35, 0x14, 0x99, 0x37, 0x14, 0x98, 0x37, 0x9E,
    0xB2, 0xE6, 0xFB, 0x6F, 0xE9, 0xD8, 0x70, 0x48, 0xA4, 0x15, 0x5A, 0xB3, 0x0C, 0x5B, 0xAE, 0x8F,
    0x63, 0x23, 0x2C, 0x6A, 0x8B, 0x2D, 0xEA, 0x98, 0x96, 0x75, 0xA9, 0xEB, 0xB8, 0x01, 0xF6, 0x97,
    0x6D, 0x5C, 0x85, 0x70, 0xB4, 0x7C, 0x2A, 0xB2, 0x2B, 0xE1, 0x6C, 0x2A, 0x61, 0x6D, 0x62, 0x91,
    0xEC, 0x39, 0x47, 0x76, 0xD5, 0x6F, 0xF1, 0xBA, 0xFC, 0x4D, 0xD8, 0xF9, 0x15, 0x51, 0x70, 0xC4,
    0x42, 0x78, 0xC7, 0xF2, 0xBD, 0x63, 0x1B, 0xBD, 0x09, 0xC5, 0x87, 0x21, 0x28, 0x80, 0x84, 0x52,
    0xFC, 0x60, 0xD8, 0x06, 0x70, 0x1F, 0x56, 0x26, 0xDB, 0x5E, 0x27, 0xDB, 0xF6, 0x91, 0x37, 0xB6,
    0x53, 0xEC, 0x4B, 0x72, 0x90, 0x31, 0x79, 0x58, 0xBB, 0x8C, 0x2C, 0xEB, 0x64, 0x86, 0x69, 0x7C,
    0xF1, 0xAA, 0x2E, 0xB5, 0x91, 0x2E, 0xB5, 0x07, 0x5D, 0xB3, 0xEF, 0x76, 0xCF, 0x13, 0x76, 0x2F,
    0x66, 0xF5, 0x18, 0x1D, 0x6D, 0x8C, 0x44, 0xE6, 0xA5, 0x6F, 0x3A, 0x05, 0x2B, 0x1B, 0xD4, 0x8F,
    0x18, 0xD4, 0x29, 0xB9, 0x38, 0x8A, 0x38, 0x37, 0x6A, 0x4C, 0x7F, 0x64, 0x35, 0xA5, 0x6C, 0x3F,
    0x43, 0x19, 0xF5, 0x41, 0xD9, 0x13, 0xD7, 0x13, 0x3D, 0x53, 0xD9, 0x7D, 0x86, 0xB2, 0xDF, 0x40,
    0x87, 0xDF, 0x40, 0x9B, 0xDF, 0x00, 0xC7, 0x7F, 0xF0, 0x44, 0xC8, 0x2D, 0x97, 0xA8, 0x21, 0x7D,
    0x5C, 0x3D, 0x02, 0x5F, 0x61, 0x88, 0x67, 0x1B, 0xA2, 0x25, 0x9D, 0x68, 0x49, 0x1B, 0x5A, 0xC2,
    0x09, 0xB8, 0x71, 0x32, 0xF4, 0x27, 0x97, 0xE8, 0x21, 0x83, 0x3F, 0xA2, 0x60, 0x51, 0x57, 0xB0,
    0xA8, 0x23, 0xF8, 0x4A, 0x65, 0xA8, 0x38, 0x35, 0xBC, 0xDF, 0x15, 0xDF, 0x6F, 0x18, 0x5B, 0x6B,
    0x18, 0xCB, 0x31, 0x8C, 0x65, 0x1B, 0x12, 0xAA, 0xAF, 0x12, 0xAA, 0x45, 0x84, 0x9A, 0x86, 0xF8,
    0x5A, 0x72, 0x22, 0xCF, 0x3F, 0xA5, 0xCD, 0x0C, 0xAA, 0x34, 0x89, 0x67, 0xAF, 0x8A, 0x63, 0x19,
    0x31, 0x63, 0x6E, 0x33, 0x63, 0x86, 0x98, 0x31, 0xC2, 0xC2, 0xD8, 0xAA, 0x22, 0x08, 0x62, 0x91,
    0xB7, 0x53, 0xE8, 0x36, 0x29, 0x05, 0x66, 0x09, 0xC5, 0xC6, 0x42, 0x93, 0xC7, 0x42, 0x93, 0x47,
    0x42, 0x93, 0x7B, 0xC2, 0x1F, 0xC4, 0x42, 0x2B, 0x8E, 0xC8, 0x11, 0xCB, 0xC7, 0x3B, 0x33, 0x32,
    0x36, 0xA7, 0xE6, 0x99, 0x3F, 0x5C, 0xDD, 0xF8, 0x81, 0xFA, 0x87, 0x26, 0xE7, 0x1F, 0xAE, 0x39,
    0xFB, 0x78, 0x7D, 0xA4, 0x20, 0xDA, 0xBD, 0x30, 0xDD, 0x5E, 0xEA, 0x4C, 0x57, 0x81, 0x26, 0x3D,
    0x40, 0x1D, 0x3B, 0x98, 0x31, 0xEE, 0x85, 0x57, 0x28, 0xBB, 0x53, 0x66, 0x42, 0x96, 0x79, 0x64,
    0x8D, 0x7B, 0x29, 0x94, 0x19, 0x52, 0x31, 0x43, 0x2A, 0x62, 0x48, 0x2F, 0x33, 0xA4, 0x15, 0xCC,
    0xF1, 0xA4, 0xD2, 0x77, 0xDB, 0xC9, 0xAD, 0x1B, 0x4E, 0x56, 0xAD, 0x49, 0x28, 0x33, 0x66, 0xBC,
    0x14, 0x33, 0x5E, 0x5E, 0x61, 0xBC, 0xBC, 0x5C, 0xA0, 0x8C, 0x58, 0x2A, 0x11, 0xF3, 0xD9, 0x55,
    0xE6, 0x33, 0x31, 0xF3, 0x79, 0x27, 0xF3, 0x79, 0x65, 0x91, 0x34, 0x99, 0xFD, 0xD6, 0x91, 0xD2,
    0x62, 0x73, 0xB2, 0xCA, 0x0C, 0x8E, 0xD8, 0xF7, 0x6E, 0xB1, 0xEF, 0x0D, 0xB1, 0xEF, 0x8B, 0xCB,
    0x86, 0x6B, 0xCB, 0x47, 0x53, 0x2B, 0x5F, 0xEC, 0xA6, 0x73, 0xED, 0x52, 0x2B, 0xCC, 0x8F, 0xB1,
    0x57, 0x73, 0x9B, 0xA5, 0xDC, 0xE6, 0x17, 0xDC, 0xE6, 0x5F, 0xB8, 0x2D, 0x1D, 0xBC, 0x36, 0x5A,
    0x53, 0x8F, 0x57, 0x19, 0xC7, 0x31, 0xB3, 0x64, 0x5D, 0x72, 0x89, 0xA9, 0x04, 0x2B, 0x93, 0x60,
    0xC7, 0x24, 0xD8, 0x27, 0x92, 0xA8, 0x9B, 0x12, 0x5C, 0xDD, 0x00, 0x04, 0x75, 0xA6, 0xBB, 0x95,
    0x92, 0xB7, 0xA5, 0xE7, 0x5B, 0x3D, 0xB1, 0xED, 0x54, 0xD2, 0xF1, 0x64, 0x63, 0xFB, 0x53, 0x3B,
    0xEE, 0xD3, 0xCD, 0x25, 0xCF, 0x1C, 0xB1, 0xBD, 0x04, 0xCF, 0xE2, 0x8C, 0xAD, 0x63, 0x07, 0xE9,
    0xD3, 0x1C, 0xA2, 0x8D, 0x1D, 0xA2, 0xCA, 0xDC, 0x33, 0x26, 0x0E, 0xE3, 0x7B, 0x71, 0x5E, 0x32,
    0x0F, 0x8A, 0x2A, 0xE3, 0x1E, 0xE4, 0x71, 0xCF, 0xAC, 0x71, 0xEF, 0xB4, 0x57, 0xFE, 0xB1, 0xDC,
    0xBE, 0x42, 0x6E, 0x1F, 0x53, 0x49, 0x3E, 0xAF, 0x8F, 0xD2, 0x74, 0x35, 0xB1, 0x5D, 0xE2, 0x5A,
    0x54, 0xEF, 0x90, 0x56, 0x61, 0xF9, 0xA9, 0x48, 0x5C, 0xA8, 0x84, 0xC9, 0x13, 0xE7, 0xF3, 0xC4,
    0x70, 0x04, 0xB5, 0xF7, 0xBB, 0x16, 0xD5, 0x6D, 0x85, 0xA3, 0xA6, 0xDE, 0x42, 0x25, 0xCC, 0x26,
    0x21, 0xE3, 0x92, 0x90, 0xDA, 0x22, 0x4A, 0xEA, 0xB8, 0xEA, 0x56, 0x52, 0xBB, 0x2D, 0x9D, 0x63,
    0xD9, 0xD1, 0x5A, 0xDC, 0xD1, 0x5A, 0xA4, 0x84, 0xD9, 0xD9, 0x96, 0x2B, 0x68, 0x3F, 0x21, 0xEC,
    0xF2, 0x2E, 0x3F, 0xEF, 0x94, 0x51, 0x66, 0x3D, 0xC8, 0x2E, 0xFB, 0x9D, 0x32, 0xD6, 0x60, 0x59,
    0xC1, 0x4D, 0x4E, 0xC6, 0xAD, 0xEA, 0xE0, 0x86, 0x42, 0x24, 0xB5, 0xD0, 0x46, 0x86, 0x91, 0x2B,
    0x99, 0x94, 0x61, 0x26, 0x64, 0xD8, 0xBB, 0xB2, 0x18, 0x9E, 0x0C, 0x82, 0xFA, 0x53, 0xFD, 0x38,
    0xD9, 0x4E, 0x13, 0xBE, 0x79, 0x2A, 0xD0, 0x5F, 0xF9, 0xE5, 0xBE, 0x42, 0x93, 0xDE, 0x84, 0xC4,
    0x89, 0xE3, 0x7D, 0xC6, 0xBD, 0x29, 0xAA, 0x4C, 0x78, 0x93, 0x27, 0x7C, 0xB2, 0x26, 0x7C, 0xD3,
    0x5F, 0x07, 0xC6, 0x09, 0x5A, 0x73, 0x95, 0xE4, 0x28, 0xA1, 0x74, 0xB5, 0x12, 0x7B, 0x5A, 0x13,
    0xFB, 0xDA, 0x0F, 0xB3, 0x6A, 0xB6, 0x0B, 0x5A, 0x72, 0x15, 0x7C, 0x22, 0x6A, 0xC9, 0x51, 0x32,
    0x1D, 0xB1, 0x6B, 0xB6, 0x77, 0x35, 0xE7, 0x2A, 0xC9, 0x51, 0x42, 0xE9, 0x6E, 0x26, 0xF6, 0xB6,
    0x40, 0x7D, 0x6D, 0xBE, 0xEC, 0x6A, 0xC7, 0x1E, 0x7E, 0xEE, 0x07, 0x72, 0x7A, 0xF9, 0x94, 0x5E,
    0x3E, 0x49, 0xD4, 0x94, 0x74, 0xBD, 0xD9, 0x0F, 0xB6, 0xBE, 0x56, 0x9D, 0xAB, 0x02, 0xF5, 0x7A,
    0x75, 0x66, 0x7F, 0xCD, 0xF1, 0x9B, 0x75, 0x81, 0x55, 0x15, 0xBB, 0xEE, 0x9F, 0xA5, 0xA9, 0x90,
    0x7B, 0xFF, 0x2C, 0x79, 0x98, 0x71, 0x7A, 0xB4, 0x30, 0x82, 0xCF, 0x70, 0x9E, 0xC4, 0x57, 0xA8,
    0xC0, 0x99, 0x8C, 0x2D, 0x9B, 0x8C, 0x2B, 0x9C, 0x84, 0xA0, 0x1B, 0xA7, 0x02, 0x5E, 0x07, 0x51,
    0x55, 0xA0, 0x28, 0x08, 0xCE, 0x7E, 0x13, 0x72, 0xE6, 0x6D, 0x38, 0xA1, 0x97, 0x47, 0x51, 0x81,
    0x2C, 0xE4, 0x65, 0x0B, 0x79, 0x19, 0x57, 0xF8, 0x50, 0x7F, 0x13, 0xFA, 0x7F, 0x8B, 0x84, 0x3C,
    0x8A, 0x0A, 0x8A, 0x48, 0x04, 0x47, 0x3C, 0xA8, 0x9F, 0x8F, 0x16, 0x72, 0x29, 0x2A, 0x90, 0x45,
    0xDC, 0x6C, 0x11, 0x37, 0x43, 0xCC, 0x85, 0x24, 0x7C, 0x7F, 0x71, 0x1D, 0x45, 0x05, 0xB2, 0xB8,
    0x3E, 0xBB, 0xAF, 0x3E, 0xE3, 0x5A, 0x7D, 0xD2, 0x8D, 0xC6, 0x80, 0x81, 0x4A, 0xCA, 0x4C, 0xB2,
    0x6F, 0x54, 0x12, 0x07, 0xAB, 0x8E, 0xDF, 0xBE, 0x10, 0x32, 0x42, 0xA3, 0xAA, 0x40, 0x19, 0xA1,
    0x91, 0x47, 0xE8, 0x99, 0xA3, 0x79, 0xA9, 0x8F, 0x19, 0x98, 0xF7, 0xF1, 0x39, 0x2A, 0x50, 0x95,
    0x90, 0xDF, 0x27, 0x10, 0xE5, 0xF0, 0x7D, 0xC8, 0xE7, 0x5B, 0xD1, 0xCF, 0xFE, 0x7F, 0x65, 0xFF,
    0x30, 0x07, 0x7B, 0xDD, 0xA9, 0x67, 0xD7, 0xA9, 0x87, 0xDA, 0xFF, 0xFC, 0x13, 0x21, 0xC2, 0x17,
    0xE3, 0xAB, 0xFA, 0xEC, 0xFA, 0x67, 0xEF, 0x7F, 0x03, 0x0B, 0x10, 0x3B, 0xD9
};

// Exact D65 linear Rec.709 -> Rec.2020 (same matrix as shaders.hlsl RGB709_TO_2020).
constexpr float kM[3][3] = {
    { 0.6274038959f, 0.3292830384f, 0.0433130657f },
    { 0.0690972894f, 0.9195403951f, 0.0113623156f },
    { 0.0163914389f, 0.0880133079f, 0.8955952532f }
};

struct LinearImage {
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<float> rgb; // BT.2020 linear light in nits, 3 per pixel
};

template <class Fn>
void ParallelRows(uint32_t rows, Fn&& fn) {
    const uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
    const uint32_t count = std::clamp(hw / 2u, 1u, 6u);
    if (count == 1u || rows < 64u) {
        fn(0u, rows);
        return;
    }
    // Joins on every exit path; a thread that cannot be created falls back to serial work.
    struct Joiner {
        std::vector<std::thread> threads;
        ~Joiner() {
            for (auto& t : threads) {
                if (t.joinable()) t.join();
            }
        }
    } pool;
    pool.threads.reserve(count);
    const uint32_t step = (rows + count - 1u) / count;
    for (uint32_t y = 0; y < rows; y += step) {
        const uint32_t end = std::min(rows, y + step);
        try {
            if (ShotTestHooks::failThreadSpawns.load() > 0) {
                --ShotTestHooks::failThreadSpawns;
                throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
            }
            pool.threads.emplace_back([&fn, y, end]() {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                fn(y, end);
            });
        } catch (const std::exception&) {
            fn(y, rows);
            break;
        }
    }
}

float PqEncodeNits(float nits) {
    if (!(nits > 0.0f)) return 0.0f;
    const float x = std::pow(std::min(nits, 10000.0f) * 0.0001f, 0.1593017578125f);
    return std::pow((0.8359375f + 18.8515625f * x) / (1.0f + 18.6875f * x), 78.84375f);
}

std::vector<float> HalfTable() {
    std::vector<float> t(65536);
    for (uint32_t i = 0; i < 65536u; ++i) {
        const float v = DirectX::PackedVector::XMConvertHalfToFloat(static_cast<DirectX::PackedVector::HALF>(i));
        t[i] = std::isfinite(v) ? v : 0.0f;
    }
    return t;
}

void Store2020Nits(const float r709[3], float scale, float* out) {
    for (int c = 0; c < 3; ++c) {
        // Signed Rec.709 goes through the matrix first, so wide-gamut color survives.
        const float v = (kM[c][0] * r709[0] + kM[c][1] * r709[1] + kM[c][2] * r709[2]) * scale;
        out[c] = std::clamp(v, 0.0f, 10000.0f);
    }
}

// Final FP16 scRGB (1.0 = 80 nits).
LinearImage FromFinal(const uint16_t* rgba, uint32_t w, uint32_t h, const std::vector<float>& half) {
    LinearImage img{ w, h, std::vector<float>(static_cast<size_t>(w) * h * 3) };
    ParallelRows(h, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t p = static_cast<size_t>(y) * w + x;
                const float c[3] = { half[rgba[p * 4 + 0]], half[rgba[p * 4 + 1]], half[rgba[p * 4 + 2]] };
                Store2020Nits(c, 80.0f, &img.rgb[p * 3]);
            }
        }
    });
    return img;
}

// Raw capture -> unexpanded SDR at paper white (matches Recover8 + DecodeSource in shaders.hlsl).
LinearImage FromRaw(const uint16_t* rgba, uint32_t w, uint32_t h, const std::vector<float>& half,
                    const ShotRequest& req) {
    float scale = static_cast<float>(req.sdrWhiteLevel) * 0.001f;
    if (!std::isfinite(scale) || scale <= 0.0f) scale = 1.0f;
    const float invS = 1.0f / scale;
    float decode[256]{};
    for (int i = 0; i < 256; ++i) {
        const float v = static_cast<float>(i) / 255.0f;
        if (req.eotf == SourceEotf::Gamma22) decode[i] = std::pow(v, 2.2f);
        else if (req.eotf == SourceEotf::Gamma24) decode[i] = std::pow(v, 2.4f);
        else decode[i] = (v <= 0.04045f) ? (v / 12.92f) : std::pow((v + 0.055f) / 1.055f, 2.4f);
    }
    // One entry per half bit pattern: recovered and decoded linear value.
    std::vector<float> lut(65536);
    for (uint32_t i = 0; i < 65536u; ++i) {
        const float l = std::clamp(half[i] * invS, 0.0f, 1.0f);
        float v = 0.0f;
        if (req.transport == 0u) v = (l > 0.0f) ? std::pow(l, 1.0f / 2.2f) : 0.0f;
        else v = (l <= 0.0031308f) ? (12.92f * l) : (1.055f * std::pow(l, 1.0f / 2.4f) - 0.055f);
        const float code = std::min(255.0f, std::floor(255.0f * std::clamp(v, 0.0f, 1.0f) + 0.5f));
        lut[i] = decode[static_cast<int>(code)];
    }
    LinearImage img{ w, h, std::vector<float>(static_cast<size_t>(w) * h * 3) };
    ParallelRows(h, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const size_t p = static_cast<size_t>(y) * w + x;
                const float c[3] = { lut[rgba[p * 4 + 0]], lut[rgba[p * 4 + 1]], lut[rgba[p * 4 + 2]] };
                Store2020Nits(c, req.paperWhiteNits, &img.rgb[p * 3]);
            }
        }
    });
    return img;
}

// Area (box) filter in linear light with fractional pixel coverage.
struct Span {
    uint32_t first = 0;
    std::vector<float> weights;
};

std::vector<Span> MakeSpans(uint32_t src, uint32_t dst) {
    std::vector<Span> spans(dst);
    const double ratio = static_cast<double>(src) / dst;
    for (uint32_t i = 0; i < dst; ++i) {
        const double a = i * ratio;
        const double b = std::min<double>(src, (i + 1) * ratio);
        const uint32_t first = static_cast<uint32_t>(a);
        const uint32_t last = std::min(src - 1, static_cast<uint32_t>(std::ceil(b)) - 1);
        spans[i].first = first;
        for (uint32_t s = first; s <= last; ++s) {
            const double cover = std::min<double>(b, s + 1.0) - std::max<double>(a, s);
            spans[i].weights.push_back(static_cast<float>(std::max(0.0, cover) / (b - a)));
        }
    }
    return spans;
}

LinearImage ResizeArea(const LinearImage& src, uint32_t dw, uint32_t dh) {
    const std::vector<Span> xs = MakeSpans(src.width, dw);
    const std::vector<Span> ys = MakeSpans(src.height, dh);
    std::vector<float> tmp(static_cast<size_t>(dw) * src.height * 3);
    ParallelRows(src.height, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            const float* row = &src.rgb[static_cast<size_t>(y) * src.width * 3];
            for (uint32_t x = 0; x < dw; ++x) {
                float acc[3] = {};
                for (size_t k = 0; k < xs[x].weights.size(); ++k) {
                    const float* px = row + (xs[x].first + k) * 3;
                    for (int c = 0; c < 3; ++c) acc[c] += px[c] * xs[x].weights[k];
                }
                std::memcpy(&tmp[(static_cast<size_t>(y) * dw + x) * 3], acc, sizeof(acc));
            }
        }
    });
    LinearImage out{ dw, dh, std::vector<float>(static_cast<size_t>(dw) * dh * 3) };
    ParallelRows(dh, [&](uint32_t y0, uint32_t y1) {
        for (uint32_t y = y0; y < y1; ++y) {
            float* dst = &out.rgb[static_cast<size_t>(y) * dw * 3];
            for (size_t k = 0; k < ys[y].weights.size(); ++k) {
                const float* row = &tmp[static_cast<size_t>(ys[y].first + k) * dw * 3];
                for (uint32_t i = 0; i < dw * 3; ++i) dst[i] += row[i] * ys[y].weights[k];
            }
        }
    });
    return out;
}

constexpr uint32_t kSbsGap = 4;

// PQ-encodes one image, or two panels with a black gap, into 16-bit RGB.
std::vector<uint16_t> ToPq16(const LinearImage& left, const LinearImage* right, bool tenBit, uint32_t& outW) {
    outW = right ? left.width + kSbsGap + right->width : left.width;
    std::vector<uint16_t> out(static_cast<size_t>(outW) * left.height * 3, 0);
    auto encode = [&](const LinearImage& img, uint32_t xOffset) {
        ParallelRows(img.height, [&](uint32_t y0, uint32_t y1) {
            for (uint32_t y = y0; y < y1; ++y) {
                const float* src = &img.rgb[static_cast<size_t>(y) * img.width * 3];
                uint16_t* dst = &out[(static_cast<size_t>(y) * outW + xOffset) * 3];
                for (uint32_t i = 0; i < img.width * 3; ++i) {
                    const float pq = PqEncodeNits(src[i]);
                    if (tenBit) {
                        const float level = std::floor(pq * 1023.0f + 0.5f);
                        dst[i] = static_cast<uint16_t>(std::floor(level * 65535.0f / 1023.0f + 0.5f));
                    } else {
                        dst[i] = static_cast<uint16_t>(std::floor(pq * 65535.0f + 0.5f));
                    }
                }
            }
        });
    };
    encode(left, 0);
    if (right) encode(*right, left.width + kSbsGap);
    return out;
}

uint32_t Crc32(const uint8_t* p, size_t n) {
    static const auto table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256u; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) c = table[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

void PutU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x >> 24));
    v.push_back(static_cast<uint8_t>(x >> 16));
    v.push_back(static_cast<uint8_t>(x >> 8));
    v.push_back(static_cast<uint8_t>(x));
}

uint32_t GetU32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

void AppendChunk(std::vector<uint8_t>& out, const char type[4], const std::vector<uint8_t>& data) {
    PutU32(out, static_cast<uint32_t>(data.size()));
    const size_t start = out.size();
    out.insert(out.end(), type, type + 4);
    out.insert(out.end(), data.begin(), data.end());
    PutU32(out, Crc32(out.data() + start, out.size() - start));
}

// Keeps IHDR / IDAT / IEND from the WIC stream (its sRGB, gAMA and cHRM chunks would
// contradict the ICC profile) and inserts sBIT, iCCP and cHRM right after IHDR.
bool SpliceHdrChunks(const std::vector<uint8_t>& src, std::vector<uint8_t>& out, std::wstring& err) {
    if (src.size() < 45 || std::memcmp(src.data() + 12, "IHDR", 4) != 0 || GetU32(src.data() + 8) != 13u) {
        err = L"Encoder returned an unexpected PNG layout";
        return false;
    }
    out.clear();
    out.reserve(src.size() + sizeof(kIccZlib) + 128);
    out.insert(out.end(), src.begin(), src.begin() + 33); // signature + IHDR

    AppendChunk(out, "sBIT", { 16, 16, 16 });
    std::vector<uint8_t> iccp;
    static const char kName[] = "RGB_D65_202_Rel_PeQ";
    iccp.insert(iccp.end(), kName, kName + sizeof(kName)); // includes the terminating NUL
    iccp.push_back(0);                                     // compression method: deflate
    iccp.insert(iccp.end(), kIccZlib, kIccZlib + sizeof(kIccZlib));
    AppendChunk(out, "iCCP", iccp);
    std::vector<uint8_t> chrm;
    for (uint32_t v : { 31270u, 32900u, 70800u, 29200u, 17000u, 79700u, 13100u, 4600u }) PutU32(chrm, v);
    AppendChunk(out, "cHRM", chrm);

    bool sawEnd = false;
    size_t o = 33;
    while (o + 12 <= src.size()) {
        const uint64_t len = GetU32(src.data() + o);
        if (len > src.size() - o - 12) break;
        const uint8_t* type = src.data() + o + 4;
        if (std::memcmp(type, "IDAT", 4) == 0 || std::memcmp(type, "IEND", 4) == 0) {
            out.insert(out.end(), src.begin() + static_cast<ptrdiff_t>(o),
                       src.begin() + static_cast<ptrdiff_t>(o + 12 + len));
        }
        if (std::memcmp(type, "IEND", 4) == 0) {
            sawEnd = true;
            break;
        }
        o += static_cast<size_t>(12 + len);
    }
    if (!sawEnd) {
        err = L"Encoder returned a truncated PNG";
        return false;
    }
    return true;
}

std::wstring HrText(const wchar_t* what, HRESULT hr) {
    wchar_t buf[96]{};
    std::swprintf(buf, 96, L"%ls (0x%08X)", what, static_cast<unsigned>(hr));
    return buf;
}

std::wstring NextTempPath(const std::wstring& dirPath) {
    static std::atomic<uint64_t> sTmpSeq{0};
    const uint64_t seq = sTmpSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    wchar_t tmp[128]{};
    std::swprintf(tmp, std::size(tmp), L".tmp_%lu_%llu_%llu.png",
                  GetCurrentProcessId(), QpcNowTicks(), static_cast<unsigned long long>(seq));
    return dirPath + tmp;
}

// RAII owner for a temporary file created exclusively with GENERIC_WRITE | DELETE and
// FILE_SHARE_READ (no write or delete sharing). All publication and rollback renames act
// strictly on this kernel file handle so no external writer can swap or move the file.
class OwnedTempFile {
public:
    OwnedTempFile() = default;
    ~OwnedTempFile() noexcept { CloseAndMaybeDelete(); }
    OwnedTempFile(const OwnedTempFile&) = delete;
    OwnedTempFile& operator=(const OwnedTempFile&) = delete;
    OwnedTempFile(OwnedTempFile&& o) noexcept
        : handle_(o.handle_), deleteOnClose_(o.deleteOnClose_) {
        o.handle_ = INVALID_HANDLE_VALUE;
        o.deleteOnClose_ = false;
    }
    OwnedTempFile& operator=(OwnedTempFile&& o) noexcept {
        if (this != &o) {
            CloseAndMaybeDelete();
            handle_ = o.handle_;
            deleteOnClose_ = o.deleteOnClose_;
            o.handle_ = INVALID_HANDLE_VALUE;
            o.deleteOnClose_ = false;
        }
        return *this;
    }

    bool IsOpen() const noexcept { return handle_ != INVALID_HANDLE_VALUE; }
    HANDLE Get() const noexcept { return handle_; }

    void Reset(HANDLE h, bool deleteOnClose = true) noexcept {
        CloseAndMaybeDelete();
        handle_ = h;
        deleteOnClose_ = (h != INVALID_HANDLE_VALUE) && deleteOnClose;
    }

    bool MarkDeleteDisposition() noexcept {
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        FILE_DISPOSITION_INFO fdi{};
        fdi.DeleteFile = TRUE;
        if (SetFileInformationByHandle(handle_, FileDispositionInfo, &fdi, sizeof(fdi))) {
            deleteOnClose_ = false;
            return true;
        }
        return false;
    }

    void CloseKeep() noexcept {
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        deleteOnClose_ = false;
    }

    bool CloseAndMaybeDelete() noexcept {
        if (handle_ == INVALID_HANDLE_VALUE) return true;
        bool deleted = true;
        if (deleteOnClose_) {
            FILE_DISPOSITION_INFO fdi{};
            fdi.DeleteFile = TRUE;
            deleted = (SetFileInformationByHandle(handle_, FileDispositionInfo, &fdi, sizeof(fdi)) != FALSE);
        }
        CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
        deleteOnClose_ = false;
        return deleted;
    }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    bool deleteOnClose_ = false;
};

bool RenameHandle(HANDLE h, const std::wstring& fullDestPath, std::vector<uint8_t>& buf, DWORD& outErr) noexcept {
    outErr = 0;
    if (h == INVALID_HANDLE_VALUE || fullDestPath.empty()) {
        outErr = ERROR_INVALID_PARAMETER;
        return false;
    }
    const size_t nameBytes = fullDestPath.size() * sizeof(wchar_t);
    const size_t totalBytes = offsetof(FILE_RENAME_INFO, FileName) + nameBytes;
    if (totalBytes + sizeof(wchar_t) > buf.size() || nameBytes > 0xFFFFFFFFull) {
        outErr = ERROR_INSUFFICIENT_BUFFER;
        return false;
    }
    std::memset(buf.data(), 0, totalBytes + sizeof(wchar_t));
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buf.data());
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = nullptr;
    info->FileNameLength = static_cast<DWORD>(nameBytes);
    std::memcpy(info->FileName, fullDestPath.data(), nameBytes);
    if (!SetFileInformationByHandle(h, FileRenameInfo, info, static_cast<DWORD>(totalBytes))) {
        outErr = GetLastError();
        return false;
    }
    return true;
}

bool DeleteIfIdentityMatches(const std::wstring& fullPath, const FileIdentity& expected, bool& outNotFound) noexcept {
    outNotFound = false;
    if (fullPath.empty() || !expected.valid) return false;
    HANDLE dh = CreateFileW(fullPath.c_str(), DELETE | FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (dh == INVALID_HANDLE_VALUE) {
        outNotFound = (GetLastError() == ERROR_FILE_NOT_FOUND);
        return false;
    }
    bool deleted = false;
    if (CaptureFileIdentity(dh).Matches(expected)) {
        FILE_DISPOSITION_INFO fdi{};
        fdi.DeleteFile = TRUE;
        deleted = SetFileInformationByHandle(dh, FileDispositionInfo, &fdi, sizeof(fdi)) != FALSE;
    }
    CloseHandle(dh);
    return deleted;
}

bool WriteTempFile(const std::wstring& path, const std::vector<uint8_t>& data,
                   OwnedTempFile& outFile, bool& outFileLeftOnDisk, FileIdentity* outLeftIdentity = nullptr) {
    outFile.CloseKeep();
    outFileLeftOnDisk = false;
    if (outLeftIdentity) *outLeftIdentity = {};
    HANDLE raw = CreateFileW(path.c_str(), GENERIC_WRITE | DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
                             CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE) {
        return false; // never touch a pre-existing file
    }
    OwnedTempFile h;
    h.Reset(raw, true);
    DWORD written = 0;
    bool ok = WriteFile(h.Get(), data.data(), static_cast<DWORD>(data.size()), &written, nullptr) &&
              written == data.size();
    if (ok && ShotTestHooks::failWriteFlush.exchange(0) != 0) {
        ok = false;
    } else if (ok) {
        ok = FlushFileBuffers(h.Get()) != FALSE;
    }
    if (!ok) {
        if (auto hook = ShotTestHooks::onTempWriteFailed.load()) {
            // Test hook may open the file without FILE_SHARE_DELETE to verify surviving-temp reporting.
            const FileIdentity writtenId = CaptureFileIdentity(h.Get());
            h.CloseKeep();
            hook(path);
            bool notFound = false;
            const bool deleted = writtenId.valid && DeleteIfIdentityMatches(path, writtenId, notFound);
            outFileLeftOnDisk = !deleted && !notFound;
            if (outFileLeftOnDisk && outLeftIdentity) *outLeftIdentity = writtenId;
        } else {
            const FileIdentity writtenId = CaptureFileIdentity(h.Get());
            const bool dispOk = h.MarkDeleteDisposition();
            h.CloseKeep();
            if (!dispOk) {
                outFileLeftOnDisk = (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES);
                if (outFileLeftOnDisk && outLeftIdentity) *outLeftIdentity = writtenId;
            }
        }
        return false;
    }
    outFile = std::move(h);
    return true;
}

std::wstring FinalPathOf(HANDLE h) {
    std::wstring buf(32768, L'\0');
    const DWORD n = GetFinalPathNameByHandleW(h, buf.data(), static_cast<DWORD>(buf.size()),
                                              FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n == 0 || n >= buf.size()) return L"";
    buf.resize(n);
    while (!buf.empty() && buf.back() == L'\\') buf.pop_back();
    return buf;
}

// Holds the output folder open while files are created and renamed in it. It must be a plain
// directory (no junction or symlink) that resolves to exactly "<resolved parent>\<leaf>".
class PinnedDirectory {
public:
    PinnedDirectory() = default;
    ~PinnedDirectory() {
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
    }
    PinnedDirectory(const PinnedDirectory&) = delete;
    PinnedDirectory& operator=(const PinnedDirectory&) = delete;

    bool Open(std::wstring dir, std::wstring& err) {
        while (!dir.empty() && dir.back() == L'\\') dir.pop_back();
        const bool absolute = (dir.size() > 3 && dir[1] == L':' && dir[2] == L'\\') || dir.rfind(L"\\\\", 0) == 0;
        const size_t slash = dir.find_last_of(L'\\');
        if (!absolute || slash == std::wstring::npos || slash + 1 >= dir.size()) {
            err = L"Screenshots folder has no usable absolute path";
            return false;
        }
        const std::wstring leaf = dir.substr(slash + 1);
        const std::wstring parent = dir.substr(0, slash + 1);
        if (!CreateDirectoryW(dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) {
            err = L"Screenshots folder cannot be created";
            return false;
        }
        handle_ = CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        BY_HANDLE_FILE_INFORMATION info{};
        if (handle_ == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle_, &info) ||
            !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            err = L"Screenshots folder is unavailable";
            return false;
        }
        if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
            err = L"Screenshots folder is a link or junction; refusing to write";
            return false;
        }
        HANDLE up = CreateFileW(parent.c_str(), FILE_READ_ATTRIBUTES,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        const std::wstring upPath = (up != INVALID_HANDLE_VALUE) ? FinalPathOf(up) : std::wstring{};
        if (up != INVALID_HANDLE_VALUE) CloseHandle(up);
        const std::wstring self = FinalPathOf(handle_);
        if (upPath.empty() || self.empty() || _wcsicmp(self.c_str(), (upPath + L"\\" + leaf).c_str()) != 0) {
            err = L"Screenshots folder does not resolve inside its parent";
            return false;
        }
        resolved_ = self + L"\\";
        return true;
    }

    const std::wstring& Path() const { return resolved_; }

private:
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::wstring resolved_;
};

struct EncodedShot {
    const wchar_t* kind = L"";
    std::vector<uint8_t> png;
    uint32_t width = 0;
    uint32_t height = 0;
    std::wstring tmpPath;
    FileIdentity tmpIdentity{};
    OwnedTempFile file;
};

// Encodes one output, downscaling in linear light until the Discord limit is met.
bool EncodeImage(const ShotRequest& req, const LinearImage& left, const LinearImage* right,
                 EncodedShot& out, std::wstring& err) {
    const bool discord = (req.size == ShotSize::Discord);
    std::vector<uint32_t> widths{ left.width };
    if (discord) {
        for (uint32_t w : { 3840u, 3200u, 2560u, 2240u, 1920u, 1600u, 1280u, 960u, 640u }) {
            if (w < left.width) widths.push_back(w);
        }
    }
    for (size_t i = 0; i < widths.size(); ++i) {
        const uint32_t pw = widths[i];
        const uint32_t ph = std::max(1u, static_cast<uint32_t>(
            std::llround(static_cast<double>(left.height) * pw / left.width)));
        LinearImage l, r;
        const LinearImage* lp = &left;
        const LinearImage* rp = right;
        if (pw != left.width) {
            l = ResizeArea(left, pw, ph);
            lp = &l;
            if (right) {
                r = ResizeArea(*right, pw, ph);
                rp = &r;
            }
        }
        uint32_t outW = 0;
        const std::vector<uint16_t> pq = ToPq16(*lp, rp, discord, outW);
        if (!EncodeHdrPng(pq.data(), outW, lp->height, out.png, err)) return false;
        out.width = outW;
        out.height = lp->height;
        if (!discord || out.png.size() < kDiscordPngLimit) return true;
    }
    err = L"Image cannot be reduced below the Discord limit";
    return false;
}

std::wstring ShotName(const SYSTEMTIME& t, int attempt, const wchar_t* kind) {
    wchar_t suffix[8]{};
    if (attempt > 1) std::swprintf(suffix, 8, L"-%d", attempt);
    wchar_t name[96]{};
    std::swprintf(name, 96, L"WGC_HDR_%04u%02u%02u_%02u%02u%02u%ls_%ls.png",
                  t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, suffix, kind);
    return name;
}

// Publishes the encoded images under ONE shared stem (timestamp + collision suffix). Names of
// every requested kind must be free, and an existing file is never replaced. All renames and
// rollbacks operate strictly on the open OwnedTempFile handles with zero heap allocations
// between FileRenameInfo calls.
bool CommitShots(const PinnedDirectory& dir, const std::wstring& shownDir, const SYSTEMTIME& t,
                 const std::vector<const wchar_t*>& kinds, std::vector<EncodedShot>& shots,
                 std::vector<ShotFile>& files, std::wstring& err) {
    ShotTestHooks::lastStrandedNames.clear();
    ShotTestHooks::lastStrandedFiles.clear();
    ShotTestHooks::lastPublishedFinalPath.clear();

    size_t ready = 0;
    for (auto& s : shots) {
        s.tmpPath = NextTempPath(dir.Path());
        bool leftOnDisk = false;
        if (!WriteTempFile(s.tmpPath, s.png, s.file, leftOnDisk, &s.tmpIdentity)) {
            if (!leftOnDisk) {
                s.tmpPath.clear();
                s.tmpIdentity = {};
            }
            err = L"Could not write to the screenshots folder";
            break;
        }
        ++ready;
    }

    static const std::wstring kEmptyPath;
    static constexpr const wchar_t* kRollbackPrefix = L"Rollback failed; left on disk:";

    for (int attempt = 1; attempt <= 99 && ready > 0 && err.empty(); ++attempt) {
        bool taken = false;
        for (const wchar_t* kind : kinds) {
            const std::wstring path = dir.Path() + ShotName(t, attempt, kind);
            taken = taken || GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        }
        if (taken) continue;

        // Pre-allocate ALL per-attempt strings, rename buffer, records, and error/stranded storage
        // BEFORE performing ANY disk rename.
        std::vector<std::wstring> finalNames(ready);
        std::vector<std::wstring> finalNameCopies(ready);
        std::vector<StrandedFileRecord> preparedStranded(ready);
        std::vector<std::wstring> finalPaths(ready);
        std::vector<std::wstring> shownPaths(ready);
        std::vector<std::wstring> rollbackTmpPaths(ready);
        std::vector<std::wstring> vacatedTmpPaths(ready);
        std::vector<ShotFile> preparedFiles(ready);
        std::vector<uint8_t> isPublished(ready, 0);
        std::vector<uint8_t> needsRewrite(ready, 0);
        size_t maxDestLen = 0;
        size_t strandedCap = std::wcslen(kRollbackPrefix);
        for (size_t i = 0; i < ready; ++i) {
            finalNames[i] = ShotName(t, attempt, shots[i].kind);
            finalNameCopies[i] = finalNames[i];
            preparedStranded[i].name = finalNames[i];
            finalPaths[i] = dir.Path() + finalNames[i];
            shownPaths[i] = shownDir + finalNames[i];
            rollbackTmpPaths[i] = NextTempPath(dir.Path());
            maxDestLen = std::max(maxDestLen, std::max(finalPaths[i].size(), rollbackTmpPaths[i].size()));
            strandedCap += 1 + finalNames[i].size();
            preparedFiles[i].name = finalNames[i];
            preparedFiles[i].path = shownPaths[i];
            preparedFiles[i].bytes = shots[i].png.size();
            preparedFiles[i].width = shots[i].width;
            preparedFiles[i].height = shots[i].height;
        }
        std::vector<uint8_t> renameBuf(offsetof(FILE_RENAME_INFO, FileName) + maxDestLen * sizeof(wchar_t) + sizeof(wchar_t));
        files.reserve(ready);
        ShotTestHooks::lastStrandedNames.reserve(ready);
        ShotTestHooks::lastStrandedFiles.reserve(ready);
        std::wstring strandedMsg;
        strandedMsg.reserve(strandedCap);
        if (ShotTestHooks::onCollideBeforeRollback.load() != nullptr) {
            ShotTestHooks::lastPublishedFinalPath.reserve(maxDestLen);
        }

        // --- Zero-allocation handle-based publication / rollback section ---
        size_t moved = 0;
        DWORD failure = 0;
        for (; moved < ready; ++moved) {
            if (ShotTestHooks::collideAtMove.load() == static_cast<int>(moved + 1)) {
                ShotTestHooks::collideAtMove = 0;
                if (auto hook = ShotTestHooks::onCollideBeforeRollback.load()) {
                    if (moved > 0 && ShotTestHooks::lastPublishedFinalPath.capacity() >= finalPaths[0].size()) {
                        ShotTestHooks::lastPublishedFinalPath.assign(finalPaths[0].data(), finalPaths[0].size());
                    } else {
                        ShotTestHooks::lastPublishedFinalPath.clear();
                    }
                    hook(moved > 0 ? vacatedTmpPaths[0] : kEmptyPath);
                    ShotTestHooks::lastPublishedFinalPath.clear();
                }
                failure = ERROR_ALREADY_EXISTS;
                break;
            }
            DWORD rnErr = 0;
            if (!RenameHandle(shots[moved].file.Get(), finalPaths[moved], renameBuf, rnErr)) {
                failure = rnErr;
                break;
            }
            // Transfer vacated temporary name with noexcept move immediately after publication.
            vacatedTmpPaths[moved] = std::move(shots[moved].tmpPath);
            shots[moved].tmpPath.clear();
            isPublished[moved] = 1;
        }

        if (failure == ERROR_ALREADY_EXISTS || failure == ERROR_FILE_EXISTS) {
            // Lost a race for this stem: roll back each already-published handle strictly via
            // FileRenameInfo to a pre-allocated unique temp path (never by pathname).
            for (size_t i = 0; i < moved; ++i) {
                const bool forced = ShotTestHooks::failRollback.load() != 0;
                DWORD rbErr = 0;
                if (!forced && RenameHandle(shots[i].file.Get(), rollbackTmpPaths[i], renameBuf, rbErr)) {
                    shots[i].tmpPath = std::move(rollbackTmpPaths[i]);
                    rollbackTmpPaths[i].clear();
                    isPublished[i] = 0;
                    continue;
                }
                if (!forced && shots[i].file.MarkDeleteDisposition()) {
                    shots[i].file.CloseKeep();
                    isPublished[i] = 0;
                    needsRewrite[i] = 1;
                    continue;
                }
                // Stranded: capture identity on open handle before closing, record without allocating.
                preparedStranded[i].identity = CaptureFileIdentity(shots[i].file.Get());
                shots[i].file.CloseKeep();
                isPublished[i] = 0;
                if (strandedMsg.empty()) strandedMsg.assign(kRollbackPrefix);
                strandedMsg.push_back(L' ');
                strandedMsg.append(finalNames[i]);
                ShotTestHooks::lastStrandedNames.push_back(std::move(finalNameCopies[i]));
                ShotTestHooks::lastStrandedFiles.push_back(std::move(preparedStranded[i]));
            }
            if (!strandedMsg.empty()) {
                err = std::move(strandedMsg);
                break;
            }
            // --- End zero-allocation section: rewrite any disposition-deleted files ---
            for (size_t i = 0; i < moved; ++i) {
                if (!needsRewrite[i]) continue;
                const std::wstring freshTmp = NextTempPath(dir.Path());
                bool leftOnDisk = false;
                if (!WriteTempFile(freshTmp, shots[i].png, shots[i].file, leftOnDisk, &shots[i].tmpIdentity)) {
                    if (leftOnDisk) shots[i].tmpPath = freshTmp;
                    err = L"Could not rewrite after a name collision";
                    break;
                }
                shots[i].tmpPath = freshTmp;
                shots[i].tmpIdentity = {};
            }
            if (!err.empty()) break;
            continue;
        }

        // Release handles for published files ONLY after the publish loop completes.
        for (size_t i = 0; i < moved; ++i) {
            if (isPublished[i]) {
                preparedFiles[i].identity = CaptureFileIdentity(shots[i].file.Get());
                shots[i].file.CloseKeep();
                isPublished[i] = 0;
                files.push_back(std::move(preparedFiles[i]));
            }
        }
        // --- End zero-allocation section ---
        if (moved < ready) err = L"Could not finalize a screenshot file";
        break;
    }

    bool leftover = false;
    for (auto& s : shots) {
        if (s.file.IsOpen()) {
            if (!s.file.CloseAndMaybeDelete()) {
                if (!s.tmpPath.empty() && GetFileAttributesW(s.tmpPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    leftover = true;
                    err += L"; temporary file left on disk: " + s.tmpPath.substr(s.tmpPath.find_last_of(L'\\') + 1);
                }
            }
            continue;
        }
        if (!s.tmpPath.empty()) {
            bool notFound = false;
            if (s.tmpIdentity.valid) {
                if (DeleteIfIdentityMatches(s.tmpPath, s.tmpIdentity, notFound) || notFound) continue;
            } else if (GetFileAttributesW(s.tmpPath.c_str()) == INVALID_FILE_ATTRIBUTES &&
                       GetLastError() == ERROR_FILE_NOT_FOUND) {
                continue;
            }
            leftover = true;
            err += L"; temporary file left on disk: " + s.tmpPath.substr(s.tmpPath.find_last_of(L'\\') + 1);
        }
    }
    if (!leftover && files.size() == kinds.size()) return true;
    if (err.empty()) err = L"Could not finalize the screenshot files";
    return false;
}

} // namespace

const uint8_t* ShotIccCompressed(size_t& outSize) {
    outSize = sizeof(kIccZlib);
    return kIccZlib;
}

bool EncodeHdrPng(const uint16_t* rgb16, uint32_t width, uint32_t height,
                  std::vector<uint8_t>& outPng, std::wstring& outErr) {
    outPng.clear();
    const uint64_t bytes = static_cast<uint64_t>(width) * height * 6u;
    if (!rgb16 || width == 0 || height == 0 || bytes > 0x7FFFFFFFull) {
        outErr = L"Invalid screenshot dimensions";
        return false;
    }
    ComPtr<IWICImagingFactory> factory;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(factory.GetAddressOf()));
    ComPtr<IStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (SUCCEEDED(hr)) hr = CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf());
    if (SUCCEEDED(hr)) hr = factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.GetAddressOf());
    if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(frame.GetAddressOf(), props.GetAddressOf());
    if (SUCCEEDED(hr)) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"FilterOption");
        VARIANT value{};
        value.vt = VT_UI1;
        value.bVal = WICPngFilterAdaptive;
        hr = props->Write(1, &option, &value);
    }
    if (SUCCEEDED(hr)) hr = frame->Initialize(props.Get());
    if (SUCCEEDED(hr)) hr = frame->SetSize(width, height);
    WICPixelFormatGUID format = GUID_WICPixelFormat48bppRGB;
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (FAILED(hr)) {
        outErr = HrText(L"PNG encoder setup failed", hr);
        return false;
    }

    const bool rgb = IsEqualGUID(format, GUID_WICPixelFormat48bppRGB) != FALSE;
    if (!rgb && !IsEqualGUID(format, GUID_WICPixelFormat48bppBGR)) {
        outErr = L"PNG encoder does not accept 48-bit RGB";
        return false;
    }
    const uint32_t stride = width * 6u;
    std::vector<uint16_t> row;
    for (uint32_t y = 0; y < height && SUCCEEDED(hr); y += rgb ? height : 1u) {
        const uint16_t* src = rgb16 + static_cast<size_t>(y) * width * 3u;
        const uint32_t lines = rgb ? height : 1u;
        if (!rgb) {
            row.assign(src, src + static_cast<size_t>(width) * 3u);
            for (uint32_t x = 0; x < width; ++x) std::swap(row[x * 3], row[x * 3 + 2]);
            src = row.data();
        }
        hr = frame->WritePixels(lines, stride, stride * lines,
                                reinterpret_cast<BYTE*>(const_cast<uint16_t*>(src)));
    }
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();

    STATSTG stat{};
    if (SUCCEEDED(hr)) hr = stream->Stat(&stat, STATFLAG_NONAME);
    std::vector<uint8_t> raw;
    if (SUCCEEDED(hr)) {
        raw.resize(static_cast<size_t>(stat.cbSize.QuadPart));
        LARGE_INTEGER zero{};
        ULONG read = 0;
        hr = stream->Seek(zero, STREAM_SEEK_SET, nullptr);
        if (SUCCEEDED(hr)) hr = stream->Read(raw.data(), static_cast<ULONG>(raw.size()), &read);
        if (SUCCEEDED(hr) && read != raw.size()) hr = E_FAIL;
    }
    if (FAILED(hr)) {
        outErr = HrText(L"PNG encode failed", hr);
        return false;
    }
    return SpliceHdrChunks(raw, outPng, outErr);
}

std::wstring ScreenshotWorker::DefaultDir() {
    const std::wstring exe = GetExeDirectory();
    return exe.empty() ? std::wstring{} : exe + L"screenshots"; // never a relative path
}

bool ScreenshotWorker::Process(const ShotJob& job, std::vector<ShotFile>& outFiles, std::wstring& outErr) {
    outFiles.clear();
    outErr.clear();
    const ShotSurfaces& s = job.surfaces;
    const bool needBefore = (job.req.mode != ShotMode::After);
    if (!s.after || s.width == 0 || s.height == 0 || (needBefore && !s.before)) {
        outErr = L"No captured surfaces";
        return false;
    }
    std::wstring shownDir = job.req.outDir.empty() ? DefaultDir() : job.req.outDir;
    PinnedDirectory dir;
    if (!dir.Open(shownDir, outErr)) return false;
    if (shownDir.back() != L'\\') shownDir.push_back(L'\\');

    std::vector<const wchar_t*> kinds;
    if (job.req.mode == ShotMode::Pair) kinds = { L"before", L"after" };
    else if (job.req.mode == ShotMode::SideBySide) kinds = { L"sbs" };
    else kinds = { L"after" };

    std::vector<EncodedShot> shots;
    std::wstring encodeErr;
    try {
        const std::vector<float> half = HalfTable();
        const LinearImage after = FromFinal(s.after.get(), s.width, s.height, half);
        LinearImage before;
        if (needBefore) before = FromRaw(s.before.get(), s.width, s.height, half, job.req);
        for (size_t i = 0; i < kinds.size(); ++i) {
            const bool sbs = (job.req.mode == ShotMode::SideBySide);
            const bool isBefore = (job.req.mode == ShotMode::Pair && i == 0);
            EncodedShot shot{};
            shot.kind = kinds[i];
            if (ShotTestHooks::failEncodeAt.load() == static_cast<int>(i + 1)) {
                encodeErr = L"Injected encode failure";
                break;
            }
            if (!EncodeImage(job.req, (sbs || isBefore) ? before : after, sbs ? &after : nullptr, shot, encodeErr)) {
                break;
            }
            shots.push_back(std::move(shot));
        }
    } catch (const std::bad_alloc&) {
        encodeErr = L"Out of memory while encoding";
    } catch (...) {
        encodeErr = L"Unexpected encoder error";
    }

    try {
        const bool all = CommitShots(dir, shownDir, job.req.localTime, kinds, shots, outFiles, outErr);
        if (!encodeErr.empty()) outErr = all ? encodeErr : encodeErr + L"; " + outErr;
        return all && encodeErr.empty();
    } catch (...) {
        try {
            if (!outFiles.empty()) {
                if (outErr.empty()) outErr = L"Unexpected error after publishing screenshot file(s)";
                for (const auto& f : outFiles) {
                    if (!f.name.empty() && outErr.find(f.name) == std::wstring::npos) {
                        outErr += L"; published: " + f.name;
                    }
                }
            } else {
                outErr = L"Unexpected error while saving";
            }
            for (auto& shot : shots) {
                if (shot.file.IsOpen()) {
                    if (!shot.file.CloseAndMaybeDelete() && !shot.tmpPath.empty()) {
                        outErr += L"; temporary file left on disk: " + shot.tmpPath.substr(shot.tmpPath.find_last_of(L'\\') + 1);
                    }
                } else if (!shot.tmpPath.empty() && GetFileAttributesW(shot.tmpPath.c_str()) != INVALID_FILE_ATTRIBUTES) {
                    outErr += L"; temporary file left on disk: " + shot.tmpPath.substr(shot.tmpPath.find_last_of(L'\\') + 1);
                }
            }
        } catch (...) {
            // Never let an exception escape Process().
        }
        return false;
    }
}

// ============================================================================
// Worker thread
// ============================================================================
ScreenshotWorker::ScreenshotWorker(std::shared_ptr<AppSharedState> shared)
    : shared_(std::move(shared)) {
    if (shared_) {
        std::lock_guard<std::mutex> lock(shared_->mutex);
        shared_->savedShotPaths.reserve(64);
        shared_->savedShotIdentities.reserve(64);
        shared_->shotStatus.reserve(512);
    }
    wake_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
}

ScreenshotWorker::~ScreenshotWorker() {
    SignalStop();
    if (thread_) {
        WaitForSingleObject(thread_, INFINITE);
        SafeCloseHandle(thread_);
    }
    SafeCloseHandle(wake_);
}

bool ScreenshotWorker::Start() {
    if (thread_) return true;
    if (!wake_) return false;
    thread_ = CreateThread(nullptr, 0, &ScreenshotWorker::ThreadProc, this, 0, nullptr);
    return thread_ != nullptr;
}

void ScreenshotWorker::SignalStop() {
    {
        std::lock_guard<std::mutex> lock(mutex_); // ordered against Submit and the drain check
        stop_.store(true, std::memory_order_release);
    }
    if (wake_) SetEvent(wake_);
}

bool ScreenshotWorker::CanAccept() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size() < kShotQueueDepth && !stop_.load(std::memory_order_acquire);
}

ByteReservation ScreenshotWorker::Reserve(uint64_t rawBytes) {
    uint64_t current = reserved_->load(std::memory_order_acquire);
    do {
        if (rawBytes > kShotByteBudget || current > kShotByteBudget - rawBytes) return {};
    } while (!reserved_->compare_exchange_weak(current, current + rawBytes, std::memory_order_acq_rel));
    return ByteReservation(reserved_, rawBytes);
}

uint64_t ScreenshotWorker::PayloadBytes(const ShotSurfaces& s) {
    const uint64_t surface = static_cast<uint64_t>(s.width) * s.height * 8u;
    return surface * ((s.after ? 1u : 0u) + (s.before ? 1u : 0u));
}

bool ScreenshotWorker::Submit(std::unique_ptr<ShotJob> job) {
    if (!job || !thread_) return false;
    const uint64_t payload = PayloadBytes(job->surfaces);
    if (payload == 0 || !job->reservation.BoundTo(reserved_) || job->reservation.Bytes() != payload) return false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (queue_.size() >= kShotQueueDepth || stop_.load(std::memory_order_acquire)) return false;
        queue_.push_back(std::move(job));
    }
    SetEvent(wake_);
    return true;
}

DWORD WINAPI ScreenshotWorker::ThreadProc(LPVOID param) {
    struct ComScope {
        HRESULT hr;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
        ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } com;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    static_cast<ScreenshotWorker*>(param)->Run(SUCCEEDED(com.hr));
    return 0;
}

void TransferShotPathsNoexcept(AppSharedState& shared, std::vector<ShotFile>& files) noexcept {
    if (files.empty()) return;
    std::lock_guard<std::mutex> lock(shared.mutex);
    for (auto& f : files) {
        if (f.path.empty()) continue;
        const size_t minCap = std::min(shared.savedShotPaths.capacity(), shared.savedShotIdentities.capacity());
        if (shared.savedShotPaths.size() < minCap && shared.savedShotIdentities.size() == shared.savedShotPaths.size()) {
            shared.savedShotPaths.push_back(std::move(f.path));
            shared.savedShotIdentities.push_back(f.identity);
        } else if (!shared.savedShotPaths.empty() && shared.savedShotIdentities.size() == shared.savedShotPaths.size()) {
            // Ring-overwrite oldest slot without allocating.
            std::rotate(shared.savedShotPaths.begin(), shared.savedShotPaths.begin() + 1, shared.savedShotPaths.end());
            std::rotate(shared.savedShotIdentities.begin(), shared.savedShotIdentities.begin() + 1, shared.savedShotIdentities.end());
            shared.savedShotPaths.back() = std::move(f.path);
            shared.savedShotIdentities.back() = f.identity;
        }
    }
}

void ScreenshotWorker::Run(bool comReady) {
    for (;;) {
        std::unique_ptr<ShotJob> job;
        bool finished = false;
        {
            // Stop and empty are observed together, so no accepted job can be lost.
            std::lock_guard<std::mutex> lock(mutex_);
            if (!queue_.empty()) {
                job = std::move(queue_.front());
                queue_.pop_front();
            } else {
                finished = stop_.load(std::memory_order_acquire);
            }
        }
        if (finished) break;
        if (!job) {
            WaitForSingleObject(wake_, INFINITE);
            continue;
        }
        if (!comReady) {
            shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
            SetShotStatus(*shared_, L"Screenshot failed: COM initialization", 12000.0, true);
            continue;
        }
        // Pre-reserve shared notification buffers before Process() commits any file to disk.
        std::vector<ShotFile> files;
        bool hadError = false;
        try {
            {
                std::lock_guard<std::mutex> lock(shared_->mutex);
                shared_->savedShotPaths.reserve(64);
                shared_->savedShotIdentities.reserve(64);
                shared_->shotStatus.reserve(512);
            }
            SetShotStatus(*shared_, L"Encoding...", 60000.0);
            std::wstring err;
            const bool processOk = Process(*job, files, err);
            const bool ok = processOk && !files.empty();
            hadError = !ok || !err.empty();
            if (ShotTestHooks::failWorkerPostCommitAlloc.exchange(0, std::memory_order_acq_rel) != 0) {
                throw std::bad_alloc();
            }
            // Zero-allocation noexcept transfer of published file paths into shared storage.
            TransferShotPathsNoexcept(*shared_, files);

            // Pre-format completion status on the stack (zero heap allocations).
            wchar_t saved[384]{};
            size_t pos = 0;
            for (size_t i = 0; i < files.size() && pos + 8 < std::size(saved); ++i) {
                const int w = std::swprintf(saved + pos, std::size(saved) - pos,
                                            L"%ls%ls (%.1f MB)", i ? L" + " : L"",
                                            files[i].name.c_str(),
                                            static_cast<double>(files[i].bytes) / 1.0e6);
                if (w > 0 && static_cast<size_t>(w) < std::size(saved) - pos) {
                    pos += static_cast<size_t>(w);
                } else {
                    break;
                }
            }
            wchar_t msg[512]{};
            if (ok) {
                std::swprintf(msg, std::size(msg), L"Saved %ls", saved);
                SetShotStatus(*shared_, msg);
            } else {
                shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                if (files.empty()) {
                    std::swprintf(msg, std::size(msg), L"Screenshot failed: %ls", err.c_str());
                } else {
                    std::swprintf(msg, std::size(msg), L"Partial screenshot: saved only %ls; %ls", saved, err.c_str());
                }
                SetShotStatus(*shared_, msg, 15000.0, true);
            }
        } catch (...) {
            // Preserve any committed paths and advance status off "Encoding..." without allocating.
            if (!files.empty()) {
                TransferShotPathsNoexcept(*shared_, files);
                if (hadError) {
                    shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                    SetShotStatus(*shared_, L"Partial screenshot (formatting error)", 15000.0, true);
                } else {
                    SetShotStatus(*shared_, L"Saved screenshot (formatting error)", 8000.0, false);
                }
            } else {
                shared_->errorCount.fetch_add(1, std::memory_order_relaxed);
                SetShotStatus(*shared_, L"Screenshot failed: unexpected error", 15000.0, true);
            }
        }
    }
}

} // namespace wgc_itm
