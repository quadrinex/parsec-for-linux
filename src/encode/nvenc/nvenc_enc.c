/* NVENC backend — self-contained dynamically loaded CUDA + NVENC v11/v12 encoder.
 *
 * Zero compile-time dependency on CUDA or nv-codec-headers: loads libcuda.so.1 and
 * libnvidia-encode.so.1 via dlopen() at runtime.
 * Supports H.264, HEVC (Main & Main10/HDR10), and AV1 (8-bit & 10-bit when supported),
 * ultra-low-latency zero-B-frame encoding, CQP/CBR/VBR, dynamic bitrate/FPS/QP reconfig,
 * CPU upload (NV12, P010, 32-bit RGB, 10-bit RGB), and linear DMA-BUF import via
 * cuImportExternalMemory (OPAQUE_FD) with clean fallback.
 */
#define _POSIX_C_SOURCE 200809L
#include "../plh_enc_internal.h"

#include <drm_fourcc.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------- Minimal CUDA Driver API ABI ---------------- */

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef uint64_t CUdeviceptr;
typedef void *CUexternalMemory;

#define CUDA_SUCCESS 0
#define CU_MEMORYTYPE_HOST   1
#define CU_MEMORYTYPE_DEVICE 2
#define CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD 1

typedef struct {
    size_t srcXInBytes;
    size_t srcY;
    int srcMemoryType;
    const void *srcHost;
    CUdeviceptr srcDevice;
    void *srcArray;
    size_t srcPitch;
    size_t dstXInBytes;
    size_t dstY;
    int dstMemoryType;
    void *dstHost;
    CUdeviceptr dstDevice;
    void *dstArray;
    size_t dstPitch;
    size_t WidthInBytes;
    size_t Height;
} CUDA_MEMCPY2D_V2;

typedef struct {
    int type;
    union {
        int fd;
        struct { void *handle; const void *name; } win32;
        const void *nvSciBufObject;
    } handle;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
} CUDA_EXTERNAL_MEMORY_HANDLE_DESC;

typedef struct {
    unsigned long long offset;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
} CUDA_EXTERNAL_MEMORY_BUFFER_DESC;

/* ---------------- Minimal NVENC v11/v12 ABI ---------------- */

typedef int NVENCSTATUS;
#define NV_ENC_SUCCESS 0

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} NV_GUID;

static int guid_eq(const NV_GUID *a, const NV_GUID *b)
{
    return memcmp(a, b, sizeof *a) == 0;
}

static const NV_GUID NV_GUID_H264 = { 0x6bc82762u, 0x4e63u, 0x4ca4u, { 0xaa, 0x85, 0x1e, 0x50, 0xf3, 0x21, 0xf6, 0xbf } };
static const NV_GUID NV_GUID_HEVC = { 0x790cdc88u, 0x4522u, 0x4d7bu, { 0x94, 0x25, 0xbd, 0xa9, 0x97, 0x5f, 0x76, 0x03 } };
static const NV_GUID NV_GUID_AV1  = { 0x0a352289u, 0x0aa7u, 0x4759u, { 0x86, 0x2d, 0x5d, 0x15, 0xcd, 0x16, 0xd2, 0x54 } };

static const NV_GUID NV_GUID_PRESET_P1 = { 0xfc0a8d3eu, 0x45f8u, 0x4cf8u, { 0x80, 0xc7, 0x29, 0x88, 0x71, 0x59, 0x0e, 0xbf } };
static const NV_GUID NV_GUID_PRESET_P4 = { 0x90a7b826u, 0xdf06u, 0x4862u, { 0xb9, 0xd2, 0xcd, 0x6d, 0x73, 0xa0, 0x86, 0x81 } };
static const NV_GUID NV_GUID_PRESET_P6 = { 0x8e75c279u, 0x6299u, 0x4ab6u, { 0x83, 0x02, 0x0b, 0x21, 0x5a, 0x33, 0x5c, 0xf5 } };

static const NV_GUID NV_GUID_PROF_H264_BASELINE = { 0x0727bcaau, 0x78c4u, 0x4c83u, { 0x8c, 0x2f, 0xef, 0x3d, 0xff, 0x26, 0x7c, 0x6a } };
static const NV_GUID NV_GUID_PROF_H264_MAIN     = { 0x60b5c1d4u, 0x67feu, 0x4790u, { 0x94, 0xd5, 0xc4, 0x72, 0x6d, 0x7b, 0x6e, 0x6d } };
static const NV_GUID NV_GUID_PROF_H264_HIGH     = { 0xe7cbc309u, 0x4f7au, 0x4b89u, { 0xaf, 0x2a, 0xd5, 0x37, 0xc9, 0x2b, 0xe3, 0x10 } };
static const NV_GUID NV_GUID_PROF_HEVC_MAIN     = { 0xb514c39au, 0xb55bu, 0x40fau, { 0x87, 0x8f, 0xf1, 0x25, 0x3b, 0x4d, 0xfd, 0xec } };
static const NV_GUID NV_GUID_PROF_HEVC_MAIN10   = { 0xfa4d2b6cu, 0x3a5bu, 0x411au, { 0x80, 0x18, 0x0a, 0x3f, 0x5e, 0x3c, 0x9b, 0x55 } };
static const NV_GUID NV_GUID_PROF_AV1_MAIN      = { 0x5f2a39f5u, 0xf14eu, 0x4f95u, { 0x9a, 0x9e, 0xb7, 0x6d, 0x56, 0x8f, 0xcf, 0x97 } };

static inline uint32_t nv_struct_ver(uint32_t api_ver, uint32_t ver)
{
    return api_ver | (ver << 16) | (0x7u << 28);
}

#define NV_ENC_DEVICE_TYPE_CUDA 0x1u
#define NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR 0x1u
#define NV_ENC_INPUT_IMAGE 0x0u
#define NV_ENC_PIC_STRUCT_FRAME 0x1u
#define NV_ENC_INFINITE_GOPLENGTH 0xffffffffu

#define NV_ENC_TUNING_INFO_LOW_LATENCY       2u
#define NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY 3u

#define NV_ENC_PARAMS_RC_CONSTQP 0x0u
#define NV_ENC_PARAMS_RC_VBR     0x1u
#define NV_ENC_PARAMS_RC_CBR     0x2u

#define NV_ENC_BUFFER_FORMAT_NV12         0x00000001u
#define NV_ENC_BUFFER_FORMAT_YUV420_10BIT 0x00010001u
#define NV_ENC_BUFFER_FORMAT_ARGB         0x01000000u
#define NV_ENC_BUFFER_FORMAT_ARGB10       0x02000000u
#define NV_ENC_BUFFER_FORMAT_ABGR         0x10000000u
#define NV_ENC_BUFFER_FORMAT_ABGR10       0x20000000u

#define NV_ENC_CAPS_WIDTH_MAX            14u
#define NV_ENC_CAPS_HEIGHT_MAX           15u
#define NV_ENC_CAPS_SUPPORT_10BIT_ENCODE 23u

#define NV_ENC_PIC_FLAG_FORCEIDR       0x2u
#define NV_ENC_PIC_FLAG_OUTPUT_SPSPPS  0x4u

#define NV_ENC_PIC_TYPE_P   0x0u
#define NV_ENC_PIC_TYPE_I   0x2u
#define NV_ENC_PIC_TYPE_IDR 0x3u

typedef struct {
    uint32_t version;
    uint32_t deviceType;
    void    *device;
    void    *reserved;
    uint32_t apiVersion;
    uint32_t reserved1[253];
    void    *reserved2[64];
} NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS;

typedef struct {
    uint32_t version;
    uint32_t capsToQuery;
    uint32_t reserved[62];
} NV_ENC_CAPS_PARAM;

typedef struct {
    uint32_t qpInterP;
    uint32_t qpInterB;
    uint32_t qpIntra;
} NV_ENC_QP;

typedef struct {
    uint32_t version;
    uint32_t rateControlMode;
    NV_ENC_QP constQP;
    uint32_t averageBitRate;
    uint32_t maxBitRate;
    uint32_t vbvBufferSize;
    uint32_t vbvInitialDelay;
    uint32_t flags; /* enableMinQP(0), enableMaxQP(1), ..., zeroReorderDelay(9) */
    NV_ENC_QP minQP;
    NV_ENC_QP maxQP;
    NV_ENC_QP initialRCQP;
    uint32_t temporallayerIdxMask;
    uint8_t  temporalLayerQP[8];
    uint8_t  targetQuality;
    uint8_t  targetQualityLSB;
    uint16_t lookaheadDepth;
    uint8_t  lowDelayKeyFrameScale;
    uint8_t  yDcQPIndexOffset;
    uint8_t  uDcQPIndexOffset;
    uint8_t  vDcQPIndexOffset;
    uint32_t qpMapMode;
    uint32_t multiPass;
    uint32_t alphaLayerBitrateRatio;
    uint8_t  cbQPIndexOffset;
    uint8_t  crQPIndexOffset;
    uint16_t reserved2;
    uint32_t reserved[4];
} NV_ENC_RC_PARAMS;

typedef struct {
    uint32_t overscanInfoPresentFlag;
    uint32_t overscanInfo;
    uint32_t videoSignalTypePresentFlag;
    uint32_t videoFormat;
    uint32_t videoFullRangeFlag;
    uint32_t colourDescriptionPresentFlag;
    uint32_t colourPrimaries;
    uint32_t transferCharacteristics;
    uint32_t colourMatrix;
    uint32_t chromaSampleLocationFlag;
    uint32_t chromaSampleLocationTop;
    uint32_t chromaSampleLocationBot;
    uint32_t bitstreamRestrictionFlag;
    uint32_t reserved[15];
} NV_ENC_VUI_PARAMS;

typedef struct {
    uint32_t flags; /* bit 12: repeatSPSPPS */
    uint32_t level;
    uint32_t idrPeriod;
    uint32_t separateColourPlaneFlag;
    uint32_t disableDeblockingFilterIDC;
    uint32_t numTemporalLayers;
    uint32_t spsId;
    uint32_t ppsId;
    uint32_t adaptiveTransformMode;
    uint32_t fmoMode;
    uint32_t bdirectMode;
    uint32_t entropyCodingMode;
    uint32_t stereoMode;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFrames;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    NV_ENC_VUI_PARAMS h264VUIParameters;
    uint32_t ltrNumFrames;
    uint32_t ltrTrustMode;
    uint32_t chromaFormatIDC;
    uint32_t maxTemporalLayers;
    uint32_t useBFramesAsRef;
    uint32_t numRefL0;
    uint32_t numRefL1;
    uint32_t reserved1[267];
    void    *reserved2[64];
} NV_ENC_CONFIG_H264;

typedef struct {
    uint32_t level;
    uint32_t tier;
    uint32_t minCUSize;
    uint32_t maxCUSize;
    uint32_t flags; /* bit 7: repeatSPSPPS, bits 9..10: chromaFormatIDC, bits 11..13: pixelBitDepthMinus8 */
    uint32_t idrPeriod;
    uint32_t intraRefreshPeriod;
    uint32_t intraRefreshCnt;
    uint32_t maxNumRefFramesInDPB;
    uint32_t ltrNumFrames;
    uint32_t vpsId;
    uint32_t spsId;
    uint32_t ppsId;
    uint32_t sliceMode;
    uint32_t sliceModeData;
    uint32_t maxTemporalLayersMinus1;
    NV_ENC_VUI_PARAMS hevcVUIParameters;
    uint32_t ltrTrustMode;
    uint32_t useBFramesAsRef;
    uint32_t numRefL0;
    uint32_t numRefL1;
    uint32_t reserved1[214];
    void    *reserved2[64];
} NV_ENC_CONFIG_HEVC;

typedef struct {
    uint32_t  level;
    uint32_t  tier;
    uint32_t  minPartSize;
    uint32_t  maxPartSize;
    uint32_t  flags; /* bit 5: repeatSeqHdr, bits 7..8: chromaFormatIDC, bits 12..14: inputBitDepthMinus8, bits 15..17: pixelBitDepthMinus8 */
    uint32_t  idrPeriod;
    uint32_t  intraRefreshPeriod;
    uint32_t  intraRefreshCnt;
    uint32_t  maxNumRefFramesInDPB;
    uint32_t  numTileColumns;
    uint32_t  numTileRows;
    uint32_t  reserved;
    uint32_t *tileWidths;
    uint32_t *tileHeights;
    uint32_t  maxTemporalLayersMinus1;
    uint32_t  colorPrimaries;
    uint32_t  transferCharacteristics;
    uint32_t  matrixCoefficients;
    uint32_t  colorRange;
    uint32_t  chromaSamplePosition;
    uint32_t  useBFramesAsRef;
    void     *filmGrainParams;
    uint32_t  numFwdRefs;
    uint32_t  numBwdRefs;
    uint32_t  reserved1[235];
    void     *reserved2[62];
} NV_ENC_CONFIG_AV1;

typedef struct {
    uint32_t version;
    NV_GUID  profileGUID;
    uint32_t gopLength;
    int32_t  frameIntervalP;
    uint32_t monoChromeEncoding;
    uint32_t frameFieldMode;
    uint32_t mvPrecision;
    NV_ENC_RC_PARAMS rcParams;
    union {
        NV_ENC_CONFIG_H264 h264Config;
        NV_ENC_CONFIG_HEVC hevcConfig;
        NV_ENC_CONFIG_AV1  av1Config;
        uint32_t           reserved[320];
    } encodeCodecConfig;
    uint32_t reserved[278];
    void    *reserved2[64];
} NV_ENC_CONFIG;

typedef struct {
    uint32_t      version;
    NV_ENC_CONFIG presetCfg;
    uint32_t      reserved1[255];
    void         *reserved2[64];
} NV_ENC_PRESET_CONFIG;

typedef struct {
    uint32_t       version;
    NV_GUID        encodeGUID;
    NV_GUID        presetGUID;
    uint32_t       encodeWidth;
    uint32_t       encodeHeight;
    uint32_t       darWidth;
    uint32_t       darHeight;
    uint32_t       frameRateNum;
    uint32_t       frameRateDen;
    uint32_t       enableEncodeAsync;
    uint32_t       enablePTD;
    uint32_t       flags;
    uint32_t       privDataSize;
    void          *privData;
    NV_ENC_CONFIG *encodeConfig;
    uint32_t       maxEncodeWidth;
    uint32_t       maxEncodeHeight;
    uint32_t       maxMEHintCountsPerBlock[8];
    uint32_t       tuningInfo;
    uint32_t       bufferFormat;
    uint32_t       numStateBuffers;
    uint32_t       outputStatsLevel;
    uint32_t       reserved1[284];
    void          *reserved2[64];
} NV_ENC_INITIALIZE_PARAMS;

typedef struct {
    uint32_t                 version;
    NV_ENC_INITIALIZE_PARAMS reInitEncodeParams;
    uint32_t                 flags; /* bit 0: resetEncoder, bit 1: forceIDR */
} NV_ENC_RECONFIGURE_PARAMS;

typedef struct {
    uint32_t version;
    uint32_t size;
    uint32_t memoryHeap;
    uint32_t reserved;
    void    *bitstreamBuffer;
    void    *bitstreamBufferPtr;
    uint32_t reserved1[58];
    void    *reserved2[64];
} NV_ENC_CREATE_BITSTREAM_BUFFER;

typedef struct {
    uint32_t version;
    uint32_t resourceType;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t subResourceIndex;
    void    *resourceToRegister;
    void    *registeredResource;
    uint32_t bufferFormat;
    uint32_t bufferUsage;
    void    *pInputFencePoint;
    uint32_t chromaOffset[2];
    uint32_t chromaOffsetIn[2];
    uint32_t reservedInt[244];
    void    *reservedPtr[62];
} NV_ENC_REGISTER_RESOURCE;

typedef struct {
    uint32_t version;
    uint32_t subResourceIndex;
    void    *inputResource;
    void    *registeredResource;
    void    *mappedResource;
    uint32_t mappedBufferFmt;
    uint32_t reserved1[251];
    void    *reserved2[63];
} NV_ENC_MAP_INPUT_RESOURCE;

typedef struct {
    uint32_t version;
    uint32_t inputWidth;
    uint32_t inputHeight;
    uint32_t inputPitch;
    uint32_t encodePicFlags;
    uint32_t frameIdx;
    uint64_t inputTimeStamp;
    uint64_t inputDuration;
    void    *inputBuffer;
    void    *outputBitstream;
    void    *completionEvent;
    uint32_t bufferFmt;
    uint32_t pictureStruct;
    uint32_t pictureType;
    uint64_t codecPicParams[210]; /* 1680 bytes */
    uint32_t meHintCountsPerBlock[8];
    void    *meExternalHints;
    uint32_t reserved1[6];
    void    *reserved2[2];
    int8_t  *qpDeltaMap;
    uint32_t qpDeltaMapSize;
    uint32_t reservedBitFields;
    uint16_t meHintRefPicDist[2];
    void    *alphaBuffer;
    void    *meExternalSbHints;
    uint32_t meSbHintsCount;
    uint32_t stateBufferIdx;
    void    *outputReconBuffer;
    uint32_t reserved3[284];
    void    *reserved4[57];
} NV_ENC_PIC_PARAMS;

typedef struct {
    uint32_t  version;
    uint32_t  flags;
    void     *outputBitstream;
    uint32_t *sliceOffsets;
    uint32_t  frameIdx;
    uint32_t  hwEncodeStatus;
    uint32_t  numSlices;
    uint32_t  bitstreamSizeInBytes;
    uint64_t  outputTimeStamp;
    uint64_t  outputDuration;
    void     *bitstreamBufferPtr;
    uint32_t  pictureType;
    uint32_t  pictureStruct;
    uint32_t  frameAvgQP;
    uint32_t  frameSatd;
    uint32_t  ltrFrameIdx;
    uint32_t  ltrFrameBitmap;
    uint32_t  temporalId;
    uint32_t  intraMBCount;
    uint32_t  interMBCount;
    uint32_t  averageMVX;
    uint32_t  averageMVY;
    uint32_t  reserved[219];
    void     *reserved2[64];
} NV_ENC_LOCK_BITSTREAM;

typedef struct {
    uint32_t  version;
    uint32_t  inBufferSize;
    uint32_t  spsId;
    uint32_t  ppsId;
    void     *spsppsBuffer;
    uint32_t *outSPSPPSPayloadSize;
    uint32_t  reserved[250];
    void     *reserved2[64];
} NV_ENC_SEQUENCE_PARAM_PAYLOAD;

typedef struct {
    uint32_t version;
    uint32_t reserved;
    NVENCSTATUS (*nvEncOpenEncodeSession)(void *, uint32_t, void **);
    NVENCSTATUS (*nvEncGetEncodeGUIDCount)(void *, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodeProfileGUIDCount)(void *, NV_GUID, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodeProfileGUIDs)(void *, NV_GUID, NV_GUID *, uint32_t, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodeGUIDs)(void *, NV_GUID *, uint32_t, uint32_t *);
    NVENCSTATUS (*nvEncGetInputFormatCount)(void *, NV_GUID, uint32_t *);
    NVENCSTATUS (*nvEncGetInputFormats)(void *, NV_GUID, uint32_t *, uint32_t, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodeCaps)(void *, NV_GUID, NV_ENC_CAPS_PARAM *, int *);
    NVENCSTATUS (*nvEncGetEncodePresetCount)(void *, NV_GUID, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodePresetGUIDs)(void *, NV_GUID, NV_GUID *, uint32_t, uint32_t *);
    NVENCSTATUS (*nvEncGetEncodePresetConfig)(void *, NV_GUID, NV_GUID, NV_ENC_PRESET_CONFIG *);
    NVENCSTATUS (*nvEncInitializeEncoder)(void *, NV_ENC_INITIALIZE_PARAMS *);
    NVENCSTATUS (*nvEncCreateInputBuffer)(void *, void *);
    NVENCSTATUS (*nvEncDestroyInputBuffer)(void *, void *);
    NVENCSTATUS (*nvEncCreateBitstreamBuffer)(void *, NV_ENC_CREATE_BITSTREAM_BUFFER *);
    NVENCSTATUS (*nvEncDestroyBitstreamBuffer)(void *, void *);
    NVENCSTATUS (*nvEncEncodePicture)(void *, NV_ENC_PIC_PARAMS *);
    NVENCSTATUS (*nvEncLockBitstream)(void *, NV_ENC_LOCK_BITSTREAM *);
    NVENCSTATUS (*nvEncUnlockBitstream)(void *, void *);
    NVENCSTATUS (*nvEncLockInputBuffer)(void *, void *);
    NVENCSTATUS (*nvEncUnlockInputBuffer)(void *, void *);
    NVENCSTATUS (*nvEncGetEncodeStats)(void *, void *);
    NVENCSTATUS (*nvEncGetSequenceParams)(void *, NV_ENC_SEQUENCE_PARAM_PAYLOAD *);
    NVENCSTATUS (*nvEncRegisterAsyncEvent)(void *, void *);
    NVENCSTATUS (*nvEncUnregisterAsyncEvent)(void *, void *);
    NVENCSTATUS (*nvEncMapInputResource)(void *, NV_ENC_MAP_INPUT_RESOURCE *);
    NVENCSTATUS (*nvEncUnmapInputResource)(void *, void *);
    NVENCSTATUS (*nvEncDestroyEncoder)(void *);
    NVENCSTATUS (*nvEncInvalidateRefFrames)(void *, uint64_t);
    NVENCSTATUS (*nvEncOpenEncodeSessionEx)(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS *, void **);
    NVENCSTATUS (*nvEncRegisterResource)(void *, NV_ENC_REGISTER_RESOURCE *);
    NVENCSTATUS (*nvEncUnregisterResource)(void *, void *);
    NVENCSTATUS (*nvEncReconfigureEncoder)(void *, NV_ENC_RECONFIGURE_PARAMS *);
    void        *reserved1;
    NVENCSTATUS (*nvEncCreateMVBuffer)(void *, void *);
    NVENCSTATUS (*nvEncDestroyMVBuffer)(void *, void *);
    NVENCSTATUS (*nvEncRunMotionEstimationOnly)(void *, void *);
    const char *(*nvEncGetLastErrorString)(void *);
    NVENCSTATUS (*nvEncSetIOCudaStreams)(void *, void *, void *);
    NVENCSTATUS (*nvEncGetEncodePresetConfigEx)(void *, NV_GUID, NV_GUID, uint32_t, NV_ENC_PRESET_CONFIG *);
    NVENCSTATUS (*nvEncGetSequenceParamEx)(void *, NV_ENC_INITIALIZE_PARAMS *, NV_ENC_SEQUENCE_PARAM_PAYLOAD *);
    NVENCSTATUS (*nvEncRestoreEncoderState)(void *, void *);
    NVENCSTATUS (*nvEncLookaheadPicture)(void *, void *);
    void        *reserved2[275];
} NV_ENCODE_API_FUNCTION_LIST;

/* ---------------- Dynamic Loader ---------------- */

struct nv_libs {
    void *cu_so;
    void *ne_so;
    uint32_t api_maj, api_min, api_ver;

    CUresult (*cuInit)(unsigned int);
    CUresult (*cuDeviceGetCount)(int *);
    CUresult (*cuDeviceGet)(CUdevice *, int);
    CUresult (*cuDeviceGetName)(char *, int, CUdevice);
    CUresult (*cuDevicePrimaryCtxRetain)(CUcontext *, CUdevice);
    CUresult (*cuDevicePrimaryCtxRelease)(CUdevice);
    CUresult (*cuCtxPushCurrent)(CUcontext);
    CUresult (*cuCtxPopCurrent)(CUcontext *);
    CUresult (*cuMemAllocPitch)(CUdeviceptr *, size_t *, size_t, size_t, unsigned int);
    CUresult (*cuMemFree)(CUdeviceptr);
    CUresult (*cuMemcpy2D)(const CUDA_MEMCPY2D_V2 *);
    CUresult (*cuImportExternalMemory)(CUexternalMemory *, const CUDA_EXTERNAL_MEMORY_HANDLE_DESC *);
    CUresult (*cuExternalMemoryGetMappedBuffer)(CUdeviceptr *, CUexternalMemory, const CUDA_EXTERNAL_MEMORY_BUFFER_DESC *);
    CUresult (*cuDestroyExternalMemory)(CUexternalMemory);

    NVENCSTATUS (*NvEncodeAPIGetMaxSupportedVersion)(uint32_t *);
    NVENCSTATUS (*NvEncodeAPICreateInstance)(NV_ENCODE_API_FUNCTION_LIST *);
    NV_ENCODE_API_FUNCTION_LIST fn;
};

static struct nv_libs NV;
static pthread_once_t nv_once = PTHREAD_ONCE_INIT;
static int nv_loaded = -1;

static void nv_load_once(void)
{
    void *cu = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!cu) return;

    void *ne = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!ne) { dlclose(cu); return; }

#define CSYM(field, name) if (!(NV.field = dlsym(cu, name))) goto fail;
#define CSYM2(field, n1, n2) if (!(NV.field = dlsym(cu, n1)) && !(NV.field = dlsym(cu, n2))) goto fail;
    CSYM(cuInit, "cuInit")
    CSYM(cuDeviceGetCount, "cuDeviceGetCount")
    CSYM(cuDeviceGet, "cuDeviceGet")
    CSYM(cuDeviceGetName, "cuDeviceGetName")
    CSYM(cuDevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain")
    CSYM(cuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease")
    CSYM2(cuCtxPushCurrent, "cuCtxPushCurrent_v2", "cuCtxPushCurrent")
    CSYM2(cuCtxPopCurrent, "cuCtxPopCurrent_v2", "cuCtxPopCurrent")
    CSYM2(cuMemAllocPitch, "cuMemAllocPitch_v2", "cuMemAllocPitch")
    CSYM2(cuMemFree, "cuMemFree_v2", "cuMemFree")
    CSYM2(cuMemcpy2D, "cuMemcpy2D_v2", "cuMemcpy2D")
#undef CSYM
#undef CSYM2

    /* Optional DMA-BUF / external memory symbols */
    NV.cuImportExternalMemory = dlsym(cu, "cuImportExternalMemory");
    NV.cuExternalMemoryGetMappedBuffer = dlsym(cu, "cuExternalMemoryGetMappedBuffer");
    NV.cuDestroyExternalMemory = dlsym(cu, "cuDestroyExternalMemory");

    NV.NvEncodeAPIGetMaxSupportedVersion = dlsym(ne, "NvEncodeAPIGetMaxSupportedVersion");
    NV.NvEncodeAPICreateInstance = dlsym(ne, "NvEncodeAPICreateInstance");
    if (!NV.NvEncodeAPIGetMaxSupportedVersion || !NV.NvEncodeAPICreateInstance) goto fail;

    int count = 0;
    if (NV.cuInit(0) != CUDA_SUCCESS || NV.cuDeviceGetCount(&count) != CUDA_SUCCESS || count < 1)
        goto fail;

    uint32_t max_ver = 0;
    if (NV.NvEncodeAPIGetMaxSupportedVersion(&max_ver) != NV_ENC_SUCCESS) goto fail;
    uint32_t maj = max_ver >> 4;
    uint32_t min = max_ver & 0xfu;
    if (maj < 11) goto fail;
    if (maj > 12 || (maj == 12 && min > 1)) { maj = 12; min = 1; }
    NV.api_maj = maj;
    NV.api_min = min;
    NV.api_ver = maj | (min << 24);

    memset(&NV.fn, 0, sizeof NV.fn);
    NV.fn.version = nv_struct_ver(NV.api_ver, 2);
    if (NV.NvEncodeAPICreateInstance(&NV.fn) != NV_ENC_SUCCESS) goto fail;
    if (!NV.fn.nvEncOpenEncodeSessionEx || !NV.fn.nvEncInitializeEncoder ||
        !NV.fn.nvEncDestroyEncoder || !NV.fn.nvEncEncodePicture ||
        !NV.fn.nvEncLockBitstream || !NV.fn.nvEncUnlockBitstream)
        goto fail;

    NV.cu_so = cu;
    NV.ne_so = ne;
    nv_loaded = 0;
    return;

fail:
    dlclose(ne);
    dlclose(cu);
    memset(&NV, 0, sizeof NV);
}

static int nv_load(void)
{
    pthread_once(&nv_once, nv_load_once);
    return nv_loaded;
}

/* ---------------- Encoder structures ---------------- */

struct plh_surface {
    CUdeviceptr      dptr;
    CUexternalMemory ext_mem;
    void            *registered;
    uint32_t         fourcc;
    uint32_t         nv_fmt;
    uint32_t         w, h;
    size_t           pitch;
    int              semiplanar;
    int              is_10bit;
    int              imported;
};

typedef struct nv_enc {
    struct plh_encoder       base;
    CUdevice                 dev;
    CUcontext                ctx;
    void                    *enc;
    void                    *bitstream;
    plh_enc_params           p;
    NV_GUID                  codec_guid;
    NV_GUID                  preset_guid;
    NV_ENC_CONFIG            cfg;
    NV_ENC_INITIALIZE_PARAMS init;
    uint64_t                 frame_index;
    uint32_t                 frames_since_idr;
    uint8_t                 *out;
    size_t                   out_cap;
    int                      vbv_auto;
} nv_enc;

#define E(pe) ((nv_enc *)(pe))

static int drm_to_nvfmt(uint32_t f, uint32_t *nvfmt, int *semiplanar, int *is_10bit)
{
    *semiplanar = 0;
    *is_10bit = 0;
    switch (f) {
    case DRM_FORMAT_NV12:
        *nvfmt = NV_ENC_BUFFER_FORMAT_NV12; *semiplanar = 1; return 0;
    case DRM_FORMAT_P010:
        *nvfmt = NV_ENC_BUFFER_FORMAT_YUV420_10BIT; *semiplanar = 1; *is_10bit = 1; return 0;
    case DRM_FORMAT_XRGB8888:
    case DRM_FORMAT_ARGB8888:
        *nvfmt = NV_ENC_BUFFER_FORMAT_ARGB; return 0;
    case DRM_FORMAT_XBGR8888:
    case DRM_FORMAT_ABGR8888:
        *nvfmt = NV_ENC_BUFFER_FORMAT_ABGR; return 0;
    case DRM_FORMAT_XRGB2101010:
    case DRM_FORMAT_ARGB2101010:
        *nvfmt = NV_ENC_BUFFER_FORMAT_ARGB10; *is_10bit = 1; return 0;
    case DRM_FORMAT_XBGR2101010:
    case DRM_FORMAT_ABGR2101010:
        *nvfmt = NV_ENC_BUFFER_FORMAT_ABGR10; *is_10bit = 1; return 0;
    }
    return -1;
}

static int nv_get_cap(void *enc, NV_GUID codec, uint32_t cap)
{
    if (!NV.fn.nvEncGetEncodeCaps) return 0;
    NV_ENC_CAPS_PARAM cp;
    memset(&cp, 0, sizeof cp);
    cp.version = nv_struct_ver(NV.api_ver, 1);
    cp.capsToQuery = cap;
    int val = 0;
    if (NV.fn.nvEncGetEncodeCaps(enc, codec, &cp, &val) != NV_ENC_SUCCESS) return 0;
    return val;
}

static int nv_query_caps(const char *device, plh_enc_caps *c)
{
    (void)device;
    if (nv_load() != 0) return -1;

    CUdevice dev = 0;
    CUcontext ctx = NULL;
    if (NV.cuDeviceGet(&dev, 0) != CUDA_SUCCESS) return -1;
    if (NV.cuDevicePrimaryCtxRetain(&ctx, dev) != CUDA_SUCCESS) return -1;

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(ctx) != CUDA_SUCCESS) {
        NV.cuDevicePrimaryCtxRelease(dev);
        return -1;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp;
    memset(&sp, 0, sizeof sp);
    sp.version = nv_struct_ver(NV.api_ver, 1);
    sp.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    sp.device = ctx;
    sp.apiVersion = NV.api_ver;

    void *enc = NULL;
    if (NV.fn.nvEncOpenEncodeSessionEx(&sp, &enc) != NV_ENC_SUCCESS || !enc) {
        NV.cuCtxPopCurrent(&prev);
        NV.cuDevicePrimaryCtxRelease(dev);
        return -1;
    }

    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "nvenc");
    char gname[96] = "NVIDIA GPU";
    NV.cuDeviceGetName(gname, (int)sizeof gname, dev);
    snprintf(c->device, sizeof c->device, "%s (NVENC %u.%u)", gname, NV.api_maj, NV.api_min);

    uint32_t ng = 0;
    if (NV.fn.nvEncGetEncodeGUIDCount && NV.fn.nvEncGetEncodeGUIDs &&
        NV.fn.nvEncGetEncodeGUIDCount(enc, &ng) == NV_ENC_SUCCESS && ng > 0) {
        if (ng > 32) ng = 32;
        NV_GUID guids[32];
        uint32_t got = 0;
        if (NV.fn.nvEncGetEncodeGUIDs(enc, guids, ng, &got) == NV_ENC_SUCCESS) {
            for (uint32_t i = 0; i < got; i++) {
                if (guid_eq(&guids[i], &NV_GUID_H264)) {
                    c->h264 = 1;
                    c->h264_max_w = (uint32_t)nv_get_cap(enc, NV_GUID_H264, NV_ENC_CAPS_WIDTH_MAX);
                    c->h264_max_h = (uint32_t)nv_get_cap(enc, NV_GUID_H264, NV_ENC_CAPS_HEIGHT_MAX);
                } else if (guid_eq(&guids[i], &NV_GUID_HEVC)) {
                    c->hevc = 1;
                    c->hevc_max_w = (uint32_t)nv_get_cap(enc, NV_GUID_HEVC, NV_ENC_CAPS_WIDTH_MAX);
                    c->hevc_max_h = (uint32_t)nv_get_cap(enc, NV_GUID_HEVC, NV_ENC_CAPS_HEIGHT_MAX);
                    if (nv_get_cap(enc, NV_GUID_HEVC, NV_ENC_CAPS_SUPPORT_10BIT_ENCODE))
                        c->hdr10 = 1;
                } else if (guid_eq(&guids[i], &NV_GUID_AV1)) {
                    c->av1 = 1;
                    c->av1_max_w = (uint32_t)nv_get_cap(enc, NV_GUID_AV1, NV_ENC_CAPS_WIDTH_MAX);
                    c->av1_max_h = (uint32_t)nv_get_cap(enc, NV_GUID_AV1, NV_ENC_CAPS_HEIGHT_MAX);
                }
            }
        }
    }
    c->rgb_input = 1;
    c->dmabuf_import = (NV.cuImportExternalMemory && NV.cuExternalMemoryGetMappedBuffer &&
                        NV.cuDestroyExternalMemory) ? 1 : 0;

    NV.fn.nvEncDestroyEncoder(enc);
    NV.cuCtxPopCurrent(&prev);
    NV.cuDevicePrimaryCtxRelease(dev);
    return (c->h264 || c->hevc || c->av1) ? 0 : -1;
}

static void nv_destroy(plh_encoder *pe)
{
    nv_enc *e = E(pe);
    if (!e) return;
    if (e->ctx) {
        CUcontext prev = NULL;
        NV.cuCtxPushCurrent(e->ctx);
        if (e->bitstream && e->enc && NV.fn.nvEncDestroyBitstreamBuffer)
            NV.fn.nvEncDestroyBitstreamBuffer(e->enc, e->bitstream);
        if (e->enc)
            NV.fn.nvEncDestroyEncoder(e->enc);
        NV.cuCtxPopCurrent(&prev);
        NV.cuDevicePrimaryCtxRelease(e->dev);
    }
    free(e->out);
    free(e);
}

static void nv_fill_rc(nv_enc *e)
{
    const plh_enc_params *p = &e->p;
    NV_ENC_RC_PARAMS *rc = &e->cfg.rcParams;
    rc->version = nv_struct_ver(NV.api_ver, 1);
    rc->flags |= (1u << 9); /* zeroReorderDelay */
    if (p->rc == PLH_RC_CQP) {
        rc->rateControlMode = NV_ENC_PARAMS_RC_CONSTQP;
        rc->constQP.qpIntra = p->qp_i;
        rc->constQP.qpInterP = p->qp_p;
        rc->constQP.qpInterB = p->qp_p;
    } else {
        rc->rateControlMode = (p->rc == PLH_RC_VBR) ? NV_ENC_PARAMS_RC_VBR : NV_ENC_PARAMS_RC_CBR;
        rc->averageBitRate = p->bitrate;
        rc->maxBitRate = (p->rc == PLH_RC_VBR) ? p->peak_bitrate : p->bitrate;
        rc->vbvBufferSize = p->vbv_size;
        rc->vbvInitialDelay = (uint32_t)((uint64_t)p->vbv_size * 3 / 4);
    }
    if (p->min_qp) {
        rc->flags |= (1u << 0);
        rc->minQP.qpIntra = rc->minQP.qpInterP = rc->minQP.qpInterB = p->min_qp;
    }
    if (p->max_qp) {
        rc->flags |= (1u << 1);
        rc->maxQP.qpIntra = rc->maxQP.qpInterP = rc->maxQP.qpInterB = p->max_qp;
    }
}

static plh_encoder *nv_create(const char *device, const plh_enc_params *pin, char *err, size_t errlen)
{
    (void)device;
    if (nv_load() != 0) {
        if (err && errlen) snprintf(err, errlen, "nvenc: no NVIDIA GPU/libnvidia-encode");
        return NULL;
    }
    if (!pin || pin->width == 0 || pin->height == 0 || pin->width > 16384 || pin->height > 16384) {
        if (err && errlen) snprintf(err, errlen, "nvenc: invalid dimensions");
        return NULL;
    }

    nv_enc *e = calloc(1, sizeof *e);
    if (!e) {
        if (err && errlen) snprintf(err, errlen, "nvenc: out of memory");
        return NULL;
    }
    e->base.be = &plh_enc_backend_nvenc;
    e->p = *pin;
    e->vbv_auto = (pin->vbv_size == 0);
    plh_enc_params *p = &e->p;
    if (!p->fps_num) { p->fps_num = 60; p->fps_den = 1; }
    if (!p->fps_den) p->fps_den = 1;
    if (!p->qp_i) p->qp_i = 26;
    if (!p->qp_p) p->qp_p = p->qp_i;
    if (p->rc != PLH_RC_CQP) {
        if (!p->bitrate) p->bitrate = 20000000;
        if (!p->peak_bitrate || p->peak_bitrate < p->bitrate) p->peak_bitrate = p->bitrate;
        if (!p->vbv_size) {
            uint64_t vbv = (uint64_t)p->bitrate * p->fps_den * 4 / p->fps_num;
            if (vbv < 1) vbv = 1;
            if (vbv > UINT32_MAX) vbv = UINT32_MAX;
            p->vbv_size = (uint32_t)vbv;
        }
    }

    if (NV.cuDeviceGet(&e->dev, 0) != CUDA_SUCCESS ||
        NV.cuDevicePrimaryCtxRetain(&e->ctx, e->dev) != CUDA_SUCCESS) {
        plh_enc_seterr(&e->base, "nvenc: failed to acquire CUDA primary context");
        goto fail;
    }

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        plh_enc_seterr(&e->base, "nvenc: cuCtxPushCurrent failed");
        goto fail;
    }

    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sp;
    memset(&sp, 0, sizeof sp);
    sp.version = nv_struct_ver(NV.api_ver, 1);
    sp.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    sp.device = e->ctx;
    sp.apiVersion = NV.api_ver;
    NVENCSTATUS st = NV.fn.nvEncOpenEncodeSessionEx(&sp, &e->enc);
    if (st != NV_ENC_SUCCESS || !e->enc) {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(&e->base, "nvenc: nvEncOpenEncodeSessionEx failed (%d)", st);
        goto fail;
    }

    if (p->codec == PLH_CODEC_H264) e->codec_guid = NV_GUID_H264;
    else if (p->codec == PLH_CODEC_HEVC) e->codec_guid = NV_GUID_HEVC;
    else if (p->codec == PLH_CODEC_AV1) e->codec_guid = NV_GUID_AV1;
    else {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(&e->base, "nvenc: unsupported codec %d", (int)p->codec);
        goto fail;
    }

    e->preset_guid = (p->quality >= 2) ? NV_GUID_PRESET_P6 :
                     (p->quality == 1) ? NV_GUID_PRESET_P4 : NV_GUID_PRESET_P1;

    uint32_t cfg_ver = (NV.api_maj >= 12) ? 8u : 7u;
    NV_ENC_PRESET_CONFIG pcfg;
    memset(&pcfg, 0, sizeof pcfg);
    pcfg.version = nv_struct_ver(NV.api_ver, 4);
    pcfg.presetCfg.version = nv_struct_ver(NV.api_ver, cfg_ver);
    if (NV.fn.nvEncGetEncodePresetConfigEx) {
        st = NV.fn.nvEncGetEncodePresetConfigEx(e->enc, e->codec_guid, e->preset_guid,
                                                NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &pcfg);
    } else if (NV.fn.nvEncGetEncodePresetConfig) {
        st = NV.fn.nvEncGetEncodePresetConfig(e->enc, e->codec_guid, e->preset_guid, &pcfg);
    } else {
        st = -1;
    }
    if (st != NV_ENC_SUCCESS) {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(&e->base, "nvenc: preset query failed (%d) — codec unsupported on this GPU", st);
        goto fail;
    }

    e->cfg = pcfg.presetCfg;
    e->cfg.version = nv_struct_ver(NV.api_ver, cfg_ver);
    e->cfg.gopLength = p->idr_period ? p->idr_period : NV_ENC_INFINITE_GOPLENGTH;
    e->cfg.frameIntervalP = 1; /* zero B-frames */
    nv_fill_rc(e);

    if (p->codec == PLH_CODEC_H264) {
        if (p->profile == PLH_PROFILE_H264_CB) e->cfg.profileGUID = NV_GUID_PROF_H264_BASELINE;
        else if (p->profile == PLH_PROFILE_H264_MAIN) e->cfg.profileGUID = NV_GUID_PROF_H264_MAIN;
        else e->cfg.profileGUID = NV_GUID_PROF_H264_HIGH;
        e->cfg.encodeCodecConfig.h264Config.idrPeriod = e->cfg.gopLength;
        e->cfg.encodeCodecConfig.h264Config.flags |= (1u << 12); /* repeatSPSPPS */
        e->cfg.encodeCodecConfig.h264Config.maxNumRefFrames = 1;
        e->cfg.encodeCodecConfig.h264Config.chromaFormatIDC = 1;
        NV_ENC_VUI_PARAMS *vui = &e->cfg.encodeCodecConfig.h264Config.h264VUIParameters;
        vui->videoSignalTypePresentFlag = 1;
        vui->videoFormat = 5;
        vui->videoFullRangeFlag = p->full_range ? 1u : 0u;
        vui->colourDescriptionPresentFlag = 1;
        vui->colourPrimaries = 1;
        vui->transferCharacteristics = 1;
        vui->colourMatrix = 1;
    } else if (p->codec == PLH_CODEC_HEVC) {
        int main10 = (p->hdr10 != 0 || p->profile == PLH_PROFILE_HEVC_MAIN10);
        e->cfg.profileGUID = main10 ? NV_GUID_PROF_HEVC_MAIN10 : NV_GUID_PROF_HEVC_MAIN;
        e->cfg.encodeCodecConfig.hevcConfig.idrPeriod = e->cfg.gopLength;
        e->cfg.encodeCodecConfig.hevcConfig.flags |= (1u << 7); /* repeatSPSPPS */
        e->cfg.encodeCodecConfig.hevcConfig.flags =
            (e->cfg.encodeCodecConfig.hevcConfig.flags & ~(0x3u << 9)) | (1u << 9); /* chromaFormatIDC=1 */
        e->cfg.encodeCodecConfig.hevcConfig.flags =
            (e->cfg.encodeCodecConfig.hevcConfig.flags & ~(0x7u << 11)) | ((main10 ? 2u : 0u) << 11);
        e->cfg.encodeCodecConfig.hevcConfig.maxNumRefFramesInDPB = 1;
        NV_ENC_VUI_PARAMS *vui = &e->cfg.encodeCodecConfig.hevcConfig.hevcVUIParameters;
        vui->videoSignalTypePresentFlag = 1;
        vui->videoFormat = 5;
        vui->videoFullRangeFlag = p->full_range ? 1u : 0u;
        vui->colourDescriptionPresentFlag = 1;
        vui->colourPrimaries = main10 ? 9u : 1u;
        vui->transferCharacteristics = main10 ? 16u : 1u;
        vui->colourMatrix = main10 ? 9u : 1u;
    } else if (p->codec == PLH_CODEC_AV1) {
        int bit10 = (p->hdr10 != 0);
        e->cfg.profileGUID = NV_GUID_PROF_AV1_MAIN;
        e->cfg.encodeCodecConfig.av1Config.idrPeriod = e->cfg.gopLength;
        e->cfg.encodeCodecConfig.av1Config.flags |= (1u << 5); /* repeatSeqHdr */
        e->cfg.encodeCodecConfig.av1Config.flags =
            (e->cfg.encodeCodecConfig.av1Config.flags & ~(0x3u << 7)) | (1u << 7); /* chromaFormatIDC=1 */
        if (bit10) {
            e->cfg.encodeCodecConfig.av1Config.flags |= (2u << 12) | (2u << 15);
        }
        e->cfg.encodeCodecConfig.av1Config.maxNumRefFramesInDPB = 1;
        e->cfg.encodeCodecConfig.av1Config.colorPrimaries = bit10 ? 9u : 1u;
        e->cfg.encodeCodecConfig.av1Config.transferCharacteristics = bit10 ? 16u : 1u;
        e->cfg.encodeCodecConfig.av1Config.matrixCoefficients = bit10 ? 9u : 1u;
        e->cfg.encodeCodecConfig.av1Config.colorRange = p->full_range ? 1u : 0u;
    }

    memset(&e->init, 0, sizeof e->init);
    e->init.version = nv_struct_ver(NV.api_ver, 5);
    e->init.encodeGUID = e->codec_guid;
    e->init.presetGUID = e->preset_guid;
    e->init.encodeWidth = p->width;
    e->init.encodeHeight = p->height;
    e->init.darWidth = p->width;
    e->init.darHeight = p->height;
    e->init.frameRateNum = p->fps_num;
    e->init.frameRateDen = p->fps_den;
    e->init.enableEncodeAsync = 0;
    e->init.enablePTD = 1;
    e->init.encodeConfig = &e->cfg;
    e->init.maxEncodeWidth = p->width;
    e->init.maxEncodeHeight = p->height;
    e->init.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    st = NV.fn.nvEncInitializeEncoder(e->enc, &e->init);
    if (st != NV_ENC_SUCCESS) {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(&e->base, "nvenc: nvEncInitializeEncoder failed (%d)", st);
        goto fail;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bb;
    memset(&bb, 0, sizeof bb);
    bb.version = nv_struct_ver(NV.api_ver, 1);
    st = NV.fn.nvEncCreateBitstreamBuffer(e->enc, &bb);
    if (st != NV_ENC_SUCCESS || !bb.bitstreamBuffer) {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(&e->base, "nvenc: nvEncCreateBitstreamBuffer failed (%d)", st);
        goto fail;
    }
    e->bitstream = bb.bitstreamBuffer;

    NV.cuCtxPopCurrent(&prev);
    return &e->base;

fail:
    if (err && errlen) snprintf(err, errlen, "%s", e->base.err);
    nv_destroy(&e->base);
    return NULL;
}

static plh_surface *nv_alloc_surface(plh_encoder *pe, uint32_t fourcc)
{
    nv_enc *e = E(pe);
    uint32_t nvfmt = 0;
    int semiplanar = 0, is_10bit = 0;
    if (drm_to_nvfmt(fourcc, &nvfmt, &semiplanar, &is_10bit)) {
        plh_enc_seterr(pe, "nvenc: DRM format 0x%08x not supported", fourcc);
        return NULL;
    }

    plh_surface *s = calloc(1, sizeof *s);
    if (!s) { plh_enc_seterr(pe, "nvenc: out of memory"); return NULL; }

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        free(s); plh_enc_seterr(pe, "nvenc: cuCtxPushCurrent failed"); return NULL;
    }

    size_t row_bytes = semiplanar ? (size_t)e->p.width * (is_10bit ? 2u : 1u) : (size_t)e->p.width * 4u;
    size_t rows = semiplanar ? (size_t)e->p.height + ((size_t)e->p.height + 1u) / 2u : (size_t)e->p.height;
    CUresult cr = NV.cuMemAllocPitch(&s->dptr, &s->pitch, row_bytes, rows, 16);
    if (cr != CUDA_SUCCESS) {
        NV.cuCtxPopCurrent(&prev);
        free(s);
        plh_enc_seterr(pe, "nvenc: cuMemAllocPitch failed (%d)", cr);
        return NULL;
    }

    NV_ENC_REGISTER_RESOURCE rr;
    memset(&rr, 0, sizeof rr);
    rr.version = nv_struct_ver(NV.api_ver, 3);
    rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    rr.width = e->p.width;
    rr.height = e->p.height;
    rr.pitch = (uint32_t)s->pitch;
    rr.resourceToRegister = (void *)(uintptr_t)s->dptr;
    rr.bufferFormat = nvfmt;
    rr.bufferUsage = NV_ENC_INPUT_IMAGE;
    NVENCSTATUS st = NV.fn.nvEncRegisterResource(e->enc, &rr);
    if (st != NV_ENC_SUCCESS) {
        NV.cuMemFree(s->dptr);
        NV.cuCtxPopCurrent(&prev);
        free(s);
        plh_enc_seterr(pe, "nvenc: nvEncRegisterResource failed (%d)", st);
        return NULL;
    }
    NV.cuCtxPopCurrent(&prev);

    s->registered = rr.registeredResource;
    s->fourcc = fourcc;
    s->nv_fmt = nvfmt;
    s->w = e->p.width;
    s->h = e->p.height;
    s->semiplanar = semiplanar;
    s->is_10bit = is_10bit;
    return s;
}

static plh_surface *nv_import_dmabuf(plh_encoder *pe, const plh_dmabuf *b)
{
    nv_enc *e = E(pe);
    if (!NV.cuImportExternalMemory || !NV.cuExternalMemoryGetMappedBuffer || !NV.cuDestroyExternalMemory) {
        plh_enc_seterr(pe, "nvenc: CUDA external memory API unavailable");
        return NULL;
    }
    if (!b || b->num_planes < 1 || b->fd[0] < 0 || b->width != e->p.width || b->height != e->p.height ||
        (b->modifier != 0 && b->modifier != DRM_FORMAT_MOD_LINEAR)) {
        plh_enc_seterr(pe, "nvenc: DMA-BUF import requires linear matching-size buffer");
        return NULL;
    }
    uint32_t nvfmt = 0;
    int semiplanar = 0, is_10bit = 0;
    if (drm_to_nvfmt(b->drm_fourcc, &nvfmt, &semiplanar, &is_10bit)) {
        plh_enc_seterr(pe, "nvenc: DRM format 0x%08x not supported", b->drm_fourcc);
        return NULL;
    }
    int dupfd = dup(b->fd[0]);
    if (dupfd < 0) { plh_enc_seterr(pe, "nvenc: dup(dmabuf) failed"); return NULL; }

    size_t sz = b->obj_size[0] ? (size_t)b->obj_size[0] : (size_t)b->pitch[0] * (semiplanar ? (b->height * 3u / 2u) : b->height);
    if (!sz) { close(dupfd); plh_enc_seterr(pe, "nvenc: unknown DMA-BUF size"); return NULL; }

    plh_surface *s = calloc(1, sizeof *s);
    if (!s) { close(dupfd); plh_enc_seterr(pe, "nvenc: out of memory"); return NULL; }

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        close(dupfd); free(s); plh_enc_seterr(pe, "nvenc: cuCtxPushCurrent failed"); return NULL;
    }

    CUDA_EXTERNAL_MEMORY_HANDLE_DESC hd;
    memset(&hd, 0, sizeof hd);
    hd.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
    hd.handle.fd = dupfd;
    hd.size = sz;
    if (NV.cuImportExternalMemory(&s->ext_mem, &hd) != CUDA_SUCCESS) {
        close(dupfd);
        NV.cuCtxPopCurrent(&prev);
        free(s);
        plh_enc_seterr(pe, "nvenc: cuImportExternalMemory failed");
        return NULL;
    }
    /* CUDA now owns dupfd */

    CUDA_EXTERNAL_MEMORY_BUFFER_DESC bd;
    memset(&bd, 0, sizeof bd);
    bd.offset = b->offset[0];
    bd.size = sz - b->offset[0];
    if (NV.cuExternalMemoryGetMappedBuffer(&s->dptr, s->ext_mem, &bd) != CUDA_SUCCESS) {
        NV.cuDestroyExternalMemory(s->ext_mem);
        NV.cuCtxPopCurrent(&prev);
        free(s);
        plh_enc_seterr(pe, "nvenc: cuExternalMemoryGetMappedBuffer failed");
        return NULL;
    }

    NV_ENC_REGISTER_RESOURCE rr;
    memset(&rr, 0, sizeof rr);
    rr.version = nv_struct_ver(NV.api_ver, 3);
    rr.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    rr.width = b->width;
    rr.height = b->height;
    rr.pitch = b->pitch[0];
    rr.resourceToRegister = (void *)(uintptr_t)s->dptr;
    rr.bufferFormat = nvfmt;
    rr.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (semiplanar && b->num_planes >= 2 && b->offset[1] > b->offset[0])
        rr.chromaOffset[0] = b->offset[1] - b->offset[0];
    if (NV.fn.nvEncRegisterResource(e->enc, &rr) != NV_ENC_SUCCESS) {
        NV.cuMemFree(s->dptr);
        NV.cuDestroyExternalMemory(s->ext_mem);
        NV.cuCtxPopCurrent(&prev);
        free(s);
        plh_enc_seterr(pe, "nvenc: nvEncRegisterResource(dmabuf) failed");
        return NULL;
    }
    NV.cuCtxPopCurrent(&prev);

    s->registered = rr.registeredResource;
    s->fourcc = b->drm_fourcc;
    s->nv_fmt = nvfmt;
    s->w = b->width;
    s->h = b->height;
    s->pitch = b->pitch[0];
    s->semiplanar = semiplanar;
    s->is_10bit = is_10bit;
    s->imported = 1;
    return s;
}

static int nv_upload(plh_encoder *pe, plh_surface *s, const void *const pl[2], const uint32_t st[2])
{
    nv_enc *e = E(pe);
    size_t row_bytes = s->semiplanar ? (size_t)s->w * (s->is_10bit ? 2u : 1u) : (size_t)s->w * 4u;
    size_t uv_bytes = ((size_t)(s->w + 1u) & ~1u) * (s->is_10bit ? 2u : 1u);
    if (!pl[0] || st[0] < row_bytes || (s->semiplanar && (!pl[1] || st[1] < uv_bytes))) {
        plh_enc_seterr(pe, "nvenc: invalid upload plane or stride");
        return -1;
    }

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        plh_enc_seterr(pe, "nvenc: cuCtxPushCurrent failed");
        return -1;
    }

    CUDA_MEMCPY2D_V2 cp;
    memset(&cp, 0, sizeof cp);
    cp.srcMemoryType = CU_MEMORYTYPE_HOST;
    cp.srcHost = pl[0];
    cp.srcPitch = st[0];
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice = s->dptr;
    cp.dstPitch = s->pitch;
    cp.WidthInBytes = row_bytes;
    cp.Height = s->h;
    CUresult cr = NV.cuMemcpy2D(&cp);
    if (cr == CUDA_SUCCESS && s->semiplanar) {
        memset(&cp, 0, sizeof cp);
        cp.srcMemoryType = CU_MEMORYTYPE_HOST;
        cp.srcHost = pl[1];
        cp.srcPitch = st[1];
        cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
        cp.dstDevice = s->dptr + (uint64_t)s->pitch * s->h;
        cp.dstPitch = s->pitch;
        cp.WidthInBytes = uv_bytes;
        cp.Height = (s->h + 1u) / 2u;
        cr = NV.cuMemcpy2D(&cp);
    }
    NV.cuCtxPopCurrent(&prev);
    if (cr != CUDA_SUCCESS) {
        plh_enc_seterr(pe, "nvenc: cuMemcpy2D failed (%d)", cr);
        return -1;
    }
    return 0;
}

static void nv_release_surface(plh_encoder *pe, plh_surface *s)
{
    nv_enc *e = E(pe);
    if (!s) return;
    CUcontext prev = NULL;
    NV.cuCtxPushCurrent(e->ctx);
    if (s->registered && NV.fn.nvEncUnregisterResource)
        NV.fn.nvEncUnregisterResource(e->enc, s->registered);
    if (s->dptr)
        NV.cuMemFree(s->dptr);
    if (s->imported && s->ext_mem && NV.cuDestroyExternalMemory)
        NV.cuDestroyExternalMemory(s->ext_mem);
    NV.cuCtxPopCurrent(&prev);
    free(s);
}

static int nv_encode(plh_encoder *pe, plh_surface *in, uint64_t pts, unsigned flags, plh_packet *out)
{
    nv_enc *e = E(pe);
    uint64_t t0 = plh_enc_now_ns();
    int idr = e->frame_index == 0 || (flags & PLH_ENC_FORCE_IDR) ||
              (e->p.idr_period && e->frames_since_idr >= e->p.idr_period);

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        plh_enc_seterr(pe, "nvenc: cuCtxPushCurrent failed");
        return -1;
    }

    NV_ENC_MAP_INPUT_RESOURCE mp;
    memset(&mp, 0, sizeof mp);
    mp.version = nv_struct_ver(NV.api_ver, 4);
    mp.registeredResource = in->registered;
    NVENCSTATUS st = NV.fn.nvEncMapInputResource(e->enc, &mp);
    if (st != NV_ENC_SUCCESS) {
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(pe, "nvenc: nvEncMapInputResource failed (%d)", st);
        return -1;
    }

    NV_ENC_PIC_PARAMS pic;
    memset(&pic, 0, sizeof pic);
    pic.version = nv_struct_ver(NV.api_ver, 4);
    pic.inputWidth = in->w;
    pic.inputHeight = in->h;
    pic.inputPitch = (uint32_t)in->pitch;
    pic.encodePicFlags = idr ? (NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS) : 0u;
    pic.frameIdx = (uint32_t)e->frame_index;
    pic.inputTimeStamp = pts;
    pic.inputBuffer = mp.mappedResource;
    pic.outputBitstream = e->bitstream;
    pic.bufferFmt = mp.mappedBufferFmt;
    pic.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    pic.pictureType = idr ? NV_ENC_PIC_TYPE_IDR : NV_ENC_PIC_TYPE_P;

    st = NV.fn.nvEncEncodePicture(e->enc, &pic);
    if (st != NV_ENC_SUCCESS) {
        NV.fn.nvEncUnmapInputResource(e->enc, mp.mappedResource);
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(pe, "nvenc: nvEncEncodePicture failed (%d)", st);
        return -1;
    }

    NV_ENC_LOCK_BITSTREAM lb;
    memset(&lb, 0, sizeof lb);
    lb.version = nv_struct_ver(NV.api_ver, 1);
    lb.outputBitstream = e->bitstream;
    st = NV.fn.nvEncLockBitstream(e->enc, &lb);
    if (st != NV_ENC_SUCCESS) {
        NV.fn.nvEncUnmapInputResource(e->enc, mp.mappedResource);
        NV.cuCtxPopCurrent(&prev);
        plh_enc_seterr(pe, "nvenc: nvEncLockBitstream failed (%d)", st);
        return -1;
    }

    size_t sz = lb.bitstreamSizeInBytes;
    if (sz > e->out_cap) {
        uint8_t *n = realloc(e->out, sz);
        if (!n) {
            NV.fn.nvEncUnlockBitstream(e->enc, e->bitstream);
            NV.fn.nvEncUnmapInputResource(e->enc, mp.mappedResource);
            NV.cuCtxPopCurrent(&prev);
            plh_enc_seterr(pe, "nvenc: out of memory");
            return -1;
        }
        e->out = n;
        e->out_cap = sz;
    }
    if (sz > 0) memcpy(e->out, lb.bitstreamBufferPtr, sz);
    int key = (lb.pictureType == NV_ENC_PIC_TYPE_IDR || lb.pictureType == NV_ENC_PIC_TYPE_I || idr) ? 1 : 0;

    NV.fn.nvEncUnlockBitstream(e->enc, e->bitstream);
    NV.fn.nvEncUnmapInputResource(e->enc, mp.mappedResource);
    NV.cuCtxPopCurrent(&prev);

    out->data = e->out;
    out->size = sz;
    out->keyframe = key;
    out->pts = pts;
    out->frame_index = e->frame_index++;
    out->t_submit_ns = t0;
    out->t_done_ns = plh_enc_now_ns();
    e->frames_since_idr = key ? 1u : (e->frames_since_idr + 1u);
    return 0;
}

static int nv_reconfig(nv_enc *e)
{
    if (!NV.fn.nvEncReconfigureEncoder) return -1;
    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) return -1;
    NV_ENC_RECONFIGURE_PARAMS rp;
    memset(&rp, 0, sizeof rp);
    rp.version = nv_struct_ver(NV.api_ver, 1);
    rp.reInitEncodeParams = e->init;
    rp.reInitEncodeParams.encodeConfig = &e->cfg;
    NVENCSTATUS st = NV.fn.nvEncReconfigureEncoder(e->enc, &rp);
    NV.cuCtxPopCurrent(&prev);
    if (st != NV_ENC_SUCCESS) {
        plh_enc_seterr(&e->base, "nvenc: nvEncReconfigureEncoder failed (%d)", st);
        return -1;
    }
    return 0;
}

static int nv_set_bitrate(plh_encoder *pe, uint32_t br, uint32_t peak)
{
    nv_enc *e = E(pe);
    if (e->p.rc == PLH_RC_CQP) { plh_enc_seterr(pe, "nvenc: cannot set bitrate in CQP mode"); return -1; }
    if (!br) { plh_enc_seterr(pe, "nvenc: bitrate must be non-zero"); return -1; }
    if (!peak || peak < br) peak = br;
    uint64_t vbv = (uint64_t)br * e->p.fps_den * 4 / e->p.fps_num;
    if (vbv < 1) vbv = 1;
    if (vbv > UINT32_MAX) vbv = UINT32_MAX;
    e->p.bitrate = br;
    e->p.peak_bitrate = peak;
    e->p.vbv_size = (uint32_t)vbv;
    nv_fill_rc(e);
    return nv_reconfig(e);
}

static int nv_set_fps(plh_encoder *pe, uint32_t fps_num, uint32_t fps_den)
{
    nv_enc *e = E(pe);
    if (fps_num < 1 || fps_num > 65535 || fps_den < 1 || fps_den > 65535) {
        plh_enc_seterr(pe, "nvenc: invalid frame rate (%u/%u)", fps_num, fps_den);
        return -1;
    }
    e->p.fps_num = fps_num;
    e->p.fps_den = fps_den;
    e->init.frameRateNum = fps_num;
    e->init.frameRateDen = fps_den;
    if (e->p.rc != PLH_RC_CQP && e->vbv_auto) {
        uint64_t vbv = (uint64_t)e->p.bitrate * fps_den * 4 / fps_num;
        if (vbv < 1) vbv = 1;
        if (vbv > UINT32_MAX) vbv = UINT32_MAX;
        e->p.vbv_size = (uint32_t)vbv;
        nv_fill_rc(e);
    }
    return nv_reconfig(e);
}

static int nv_set_qp(plh_encoder *pe, uint32_t qp_i, uint32_t qp_p)
{
    nv_enc *e = E(pe);
    if (qp_i > 51 || qp_p > 51) {
        plh_enc_seterr(pe, "nvenc: invalid QP (%u/%u)", qp_i, qp_p);
        return -1;
    }
    if (qp_i) e->p.qp_i = qp_i;
    if (qp_p) e->p.qp_p = qp_p;
    nv_fill_rc(e);
    return (e->p.rc == PLH_RC_CQP) ? nv_reconfig(e) : 0;
}

static int nv_get_extradata(plh_encoder *pe, uint8_t *buf, size_t cap)
{
    nv_enc *e = E(pe);
    if (!NV.fn.nvEncGetSequenceParams) {
        plh_enc_seterr(pe, "nvenc: nvEncGetSequenceParams unavailable");
        return -1;
    }
    uint8_t tmp[512];
    uint32_t out_sz = 0;
    NV_ENC_SEQUENCE_PARAM_PAYLOAD sp;
    memset(&sp, 0, sizeof sp);
    sp.version = nv_struct_ver(NV.api_ver, 1);
    sp.inBufferSize = (uint32_t)sizeof tmp;
    sp.spsppsBuffer = tmp;
    sp.outSPSPPSPayloadSize = &out_sz;

    CUcontext prev = NULL;
    if (NV.cuCtxPushCurrent(e->ctx) != CUDA_SUCCESS) {
        plh_enc_seterr(pe, "nvenc: cuCtxPushCurrent failed");
        return -1;
    }
    NVENCSTATUS st = NV.fn.nvEncGetSequenceParams(e->enc, &sp);
    NV.cuCtxPopCurrent(&prev);
    if (st != NV_ENC_SUCCESS || out_sz == 0 || out_sz > sizeof tmp) {
        plh_enc_seterr(pe, "nvenc: nvEncGetSequenceParams failed (%d)", st);
        return -1;
    }
    if (buf) {
        if (out_sz > cap) { plh_enc_seterr(pe, "nvenc: extradata buffer too small"); return -1; }
        memcpy(buf, tmp, out_sz);
    }
    return (int)out_sz;
}

const struct plh_enc_backend plh_enc_backend_nvenc = {
    .name = "nvenc",
    .query_caps = nv_query_caps,
    .create = nv_create,
    .destroy = nv_destroy,
    .import_dmabuf = nv_import_dmabuf,
    .alloc_surface = nv_alloc_surface,
    .upload = nv_upload,
    .release_surface = nv_release_surface,
    .encode = nv_encode,
    .set_bitrate = nv_set_bitrate,
    .set_fps = nv_set_fps,
    .set_qp = nv_set_qp,
    .get_extradata = nv_get_extradata,
};
