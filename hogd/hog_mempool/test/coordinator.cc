#include <charconv>
#include <cstdlib>
#include <format>
#include <future>
#include <print>
#include <stdexcept>
#include <string>
#include <string_view>

#include "hogd/base/log.h"
#include "hogd/base/network.h"
#include "hogd/base/rpc_message_size.h"
#include "hogd/base/rpc_server.h"
#include "hogd/base/types.h"
#include "hogd/hog_mempool/shared.h"
#include "hogd/hog_mempool/test/coordinator.h"
#include "hogd/hog_mempool/test/loadgen.h"
#include "hogd/init.h"
#include "hogd/version.h"
#include "sched_coord.hh"
#include "x23/sockio.h"

namespace hogd {

namespace {

constexpr uint16_t kSchedulerServerPort = 7888;

std::string
create_address(uint16_t port)
{
  std::string hostname;
  CHECK_EQ(get_hostname(hostname), 0);
  return std::format("{}:{}", hostname, port);
}

int
coordinator_init(const std::string &mempool_address,
                 const std::string &loadgen_address, size_t lookahead)
{
  // Start the coordinator server.
  RpcServer<CoordinatorSchedRpc> sched;
  sched->max_message_size_ = kBulkRpcMaxMessageSize;
  CHECK_EQ(sched.start_server(kSchedulerServerPort), kSchedulerServerPort);

  // Register with the mempool.
  x23::HostPort host_port;
  if (!host_port.parse(mempool_address)) {
    throw std::runtime_error(
        std::format("Invalid mempool address: {}", mempool_address));
  }

  sched_coord_client_t client =
      create_client<SchedulerCoord1>(
          host_port, /*retry=*/true,
          /*max_message_size=*/kBulkRpcMaxMessageSize)()
          .value();
  std::string address_for_sched = create_address(kSchedulerServerPort);
  CoordCard card{.protocol = version::kHogdProtocol(),
                 .address_for_sched = address_for_sched.c_str()};
  CHECK_EQ(client.schedulercoord_intro_coord(card)(),
           CoordinatorRegistrationOutcome::CoordinatorRegistrationOK);

  // We are using loadgen to feed the mempool with traffic. Thus, we need to
  // connect to the loadgen server.
  LoadgenClientManager loadgen(loadgen_address, client, *sched->impl(),
                               /*num_accounts=*/10'000);

  info("coordinator initialization complete.");

  loadgen.run(/*print_stats=*/true, lookahead);
  // Wait forever.
  std::promise<void>().get_future().wait();

  // TODO(jhumphri): Implement shutdown path.

  return 0;
}

} // namespace

} // namespace hogd

int
main(int argc, char *argv[]) // NOLINT(bugprone-exception-escape)
{
  int ret = hogd::hogd_init(argc, argv);
  if (ret)
    return ret;
  hogd::info("starting coordinator server!");

  size_t lookahead = 0;
  if (argc == 4) {
    std::string_view arg(argv[3]);
    const auto *end = arg.data() + arg.size();
    auto [ptr, ec] = std::from_chars(arg.data(), end, lookahead);
    if (ec != std::errc{} || ptr != end) {
      std::println("lookahead must be a nonnegative integer");
      return EXIT_FAILURE;
    }
  }
  else if (argc != 3) {
    std::println(
        "usage: coordinator mempool_address loadgen_address [lookahead]");
    return EXIT_FAILURE;
  }

  std::string mempool_address = argv[1];
  std::string loadgen_address = argv[2];
  return hogd::coordinator_init(mempool_address, loadgen_address, lookahead);
}
