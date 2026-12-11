#pragma once

#include <guiddef.h>

// COM class ID of the FyxCam media source activate object. This CLSID is
// registered machine-wide under HKLM\SOFTWARE\Classes\CLSID by FyxCams.Install
// and passed to MFCreateVirtualCamera as the source identifier.
// {5F1A8C42-9D3E-4B7A-A2E1-6C8D4F5B9A30}
inline constexpr GUID CLSID_FyxCamMediaSourceActivate =
    {0x5f1a8c42, 0x9d3e, 0x4b7a, {0xa2, 0xe1, 0x6c, 0x8d, 0x4f, 0x5b, 0x9a, 0x30}};

// Custom activation attributes. The registering process sets these on the
// IMFVirtualCamera object; Frame Server forwards them to the activate, which
// hands them to the media source during ActivateObject.
// {1A2B3C4D-5E6F-4A7B-8C9D-0E1F2A3B4C5D} transport backing file path
inline constexpr GUID FYXCAM_ATTR_TRANSPORT_PATH =
    {0x1a2b3c4d, 0x5e6f, 0x4a7b, {0x8c, 0x9d, 0x0e, 0x1f, 0x2a, 0x3b, 0x4c, 0x5d}};
// {2B3C4D5E-6F7A-4B8C-9D0E-1F2A3B4C5D6E} instance id (must match header)
inline constexpr GUID FYXCAM_ATTR_INSTANCE_ID =
    {0x2b3c4d5e, 0x6f7a, 0x4b8c, {0x9d, 0x0e, 0x1f, 0x2a, 0x3b, 0x4c, 0x5d, 0x6e}};
// {3C4D5E6F-7A8B-4C9D-0E1F-2A3B4C5D6E7F} output width
inline constexpr GUID FYXCAM_ATTR_WIDTH =
    {0x3c4d5e6f, 0x7a8b, 0x4c9d, {0x0e, 0x1f, 0x2a, 0x3b, 0x4c, 0x5d, 0x6e, 0x7f}};
// {4D5E6F7A-8B9C-4D0E-1F2A-3B4C5D6E7F8A} output height
inline constexpr GUID FYXCAM_ATTR_HEIGHT =
    {0x4d5e6f7a, 0x8b9c, 0x4d0e, {0x1f, 0x2a, 0x3b, 0x4c, 0x5d, 0x6e, 0x7f, 0x8a}};
// {5E6F7A8B-9C0D-4E1F-2A3B-4C5D6E7F8A9B} output frames per second
inline constexpr GUID FYXCAM_ATTR_FPS =
    {0x5e6f7a8b, 0x9c0d, 0x4e1f, {0x2a, 0x3b, 0x4c, 0x5d, 0x6e, 0x7f, 0x8a, 0x9b}};
