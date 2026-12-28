#pragma once

#include "core/SmartCrop.h"

#if MOSAICRAFT_SMART_CROP
#include <opencv2/dnn.hpp>

namespace mosaicraft::crop_device
{
cv::dnn::Net modelNet(const std::vector<unsigned char> &bytes, CropDevice device);

#if MOSAICRAFT_SMART_CROP_CUDA
SmartCropCudaFault cudaFault(const cv::Exception &error);
void checkCudaError(CropDevice device, const cv::Exception &error, const char *code);
void requireCudaConvolutions(const cv::Ptr<const cv::dnn::Graph> &graph, const char *model);
#endif
} // namespace mosaicraft::crop_device
#endif
