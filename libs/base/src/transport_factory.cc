#include "openpico/base/domain_transport.h"
#include "openpico/base/local_stream_transport.h"
#include "openpico/base/log.h"
#include "openpico/base/tcp3_transport.h"
#include "openpico/base/transport.h"
#include "openpico/base/udp2_transport.h"
#include "openpico/base/usb2_transport.h"

namespace openpico::base {

std::shared_ptr<ITransportServer> CreateTransportServer(const TransportServerConfig& config,
                                                        std::shared_ptr<TaskQueue> task_queue) {
  switch (config.type) {
    case TransportType::kTcp:
      return std::make_shared<TransportServerTcp3>(config, std::move(task_queue));
    case TransportType::kUsb:
      return std::make_shared<TransportServerUsb2>(config);
    case TransportType::kDomain:
      return std::make_shared<TransportServerDomain>(config, std::move(task_queue));
    case TransportType::kLocalStream:
      return std::make_shared<TransportServerLocalStream>(config, std::move(task_queue));
    case TransportType::kUdp:
    case TransportType::kAoa:
    case TransportType::kFileDescriptor:
    case TransportType::kBinder:
      OPENPICO_LOG_ERROR("CreateTransportServer unsupported type={}", ToString(config.type));
      return nullptr;
  }
  return nullptr;
}

std::shared_ptr<ITransportClient> CreateTransportClient(const TransportClientConfig& config,
                                                        std::shared_ptr<TaskQueue> task_queue) {
  switch (config.type) {
    case TransportType::kTcp:
      return std::make_shared<TransportClientTcp3>(config, std::move(task_queue));
    case TransportType::kDomain:
      return std::make_shared<TransportClientDomain>(config, std::move(task_queue));
    case TransportType::kLocalStream:
      return std::make_shared<TransportClientLocalStream>(config, std::move(task_queue));
    case TransportType::kUdp:
    case TransportType::kAoa:
    case TransportType::kFileDescriptor:
    case TransportType::kUsb:
    case TransportType::kBinder:
      OPENPICO_LOG_ERROR("CreateTransportClient unsupported type={}", ToString(config.type));
      return nullptr;
  }
  return nullptr;
}

std::shared_ptr<ITransportSession> CreateTransportSession(const TransportSessionConfig& config,
                                                          std::shared_ptr<TaskQueue> task_queue) {
  if (config.type == TransportType::kUdp) {
    return std::make_shared<TransportSessionUdp2>(config, std::move(task_queue));
  }
  OPENPICO_LOG_ERROR("CreateTransportSession unsupported type={}", ToString(config.type));
  return nullptr;
}

}  // namespace openpico::base
