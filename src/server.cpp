#include <cerrno>
#include <cstdlib>
#include <iostream>

#define ASIO_NO_EXCEPTIONS 1
#include <asio.hpp>

namespace asio {
ASIO_INLINE_NAMESPACE_BEGIN
namespace detail {

template <typename Exception>
[[noreturn]] void throw_exception(const Exception &exception)
{
    if constexpr (requires { exception.what(); })
    {
        std::cerr << "asio: " << exception.what() << std::endl;
    }
    else
    {
        std::cerr << "asio: exception" << std::endl;
    }
    std::abort();
}

} // namespace detail
ASIO_INLINE_NAMESPACE_END
} // namespace asio
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined WIN32
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

#include "openvdb_utils.hpp"

#include "protocol.hpp"

using namespace std::placeholders;

using asio::ip::tcp;

// #include "memory.cpp"


constexpr uint32_t MAX_MESSAGE_BYTES = 256 * 1024 * 1024; // 256 MB for now


struct LocalPartition
{
    openvdb::FloatGrid::Ptr sdf;
    openvdb::FloatGrid::Ptr weight;
    openvdb::FloatGrid::Ptr occupancy;
};

// One phone connection. The object stays put for the life of the socket, then moves to the offline queue.
struct PhoneSession
{
    explicit PhoneSession(asio::ip::tcp::socket socket_in)
        : socket(std::move(socket_in))
    {
    }

    asio::ip::tcp::socket socket;
    uint32_t id_buffer = 0;
    uint32_t message_size = 0;
    uint32_t payload_bytes = 0;
    std::vector<char> data;
    std::map<std::string, LocalPartition> partitions;
    // Column-major local-to-global matrix. Valid once has_local_to_global is set.
    float local_to_global[16] = {};
    bool has_local_to_global = false;
    bool handed_off = false;
    std::vector<uint8_t> outgoing;
};


namespace
{
    constexpr float kPartitionSize = 4.0f;
    constexpr float kVoxelSize = 0.005f;
    constexpr float kOccupancyVoxelSize = 0.04f;
    constexpr float kTruncation = 0.03f;
    constexpr float kSampleSpacing = 0.02f;
    constexpr float kAlignTolerance = 0.05f;
    constexpr uint32_t kMaxSamplePoints = 20000;

    asio::io_context io_context;
    asio::ip::tcp::acceptor *acceptor = nullptr;

    std::list<std::unique_ptr<PhoneSession>> online_sessions;
    std::list<std::unique_ptr<PhoneSession>> offline_sessions;
    std::map<std::string, LocalPartition> global_partitions;
}

struct MapPoint
{
    float x = 0;
    float y = 0;
    float z = 0;
};

struct MapCell
{
    int x = 0;
    int y = 0;
    int z = 0;

    bool operator==(const MapCell &other) const
    {
        return x == other.x && y == other.y && z == other.z;
    }
};

struct MapCellHash
{
    size_t operator()(const MapCell &cell) const
    {
        return static_cast<size_t>(cell.x) * 73856093u
            ^ static_cast<size_t>(cell.y) * 19349663u
            ^ static_cast<size_t>(cell.z) * 83492791u;
    }
};

void session_read(PhoneSession *session);
void send_placement_result(PhoneSession *session);

MapPoint transform_point(const float matrix[16], MapPoint point)
{
    return MapPoint{
        matrix[0] * point.x + matrix[4] * point.y + matrix[8] * point.z + matrix[12],
        matrix[1] * point.x + matrix[5] * point.y + matrix[9] * point.z + matrix[13],
        matrix[2] * point.x + matrix[6] * point.y + matrix[10] * point.z + matrix[14],
    };
}

void write_identity(float matrix[16])
{
    for (int index = 0; index < 16; ++index)
    {
        matrix[index] = 0;
    }
    matrix[0] = 1;
    matrix[5] = 1;
    matrix[10] = 1;
    matrix[15] = 1;
}

bool matrix_is_identity(const float matrix[16])
{
    const float expected[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    for (int index = 0; index < 16; ++index)
    {
        if (std::fabs(matrix[index] - expected[index]) > 1.0e-5f)
        {
            return false;
        }
    }
    return true;
}

std::string partition_name_for_point(MapPoint point)
{
    const int ix = static_cast<int>(std::floor(point.x / kPartitionSize));
    const int iy = static_cast<int>(std::floor(point.y / kPartitionSize));
    const int iz = static_cast<int>(std::floor(point.z / kPartitionSize));
    char name[64];
    std::snprintf(name, sizeof(name), "partition_%d_%d_%d", ix, iy, iz);
    return name;
}

openvdb::Coord coord_for_point(MapPoint point, float voxel_size)
{
    return openvdb::Coord(static_cast<int>(std::floor(point.x / voxel_size)),
                          static_cast<int>(std::floor(point.y / voxel_size)),
                          static_cast<int>(std::floor(point.z / voxel_size)));
}

MapPoint center_for_coord(const openvdb::Coord &coord, float voxel_size)
{
    return MapPoint{(static_cast<float>(coord.x()) + 0.5f) * voxel_size,
                    (static_cast<float>(coord.y()) + 0.5f) * voxel_size,
                    (static_cast<float>(coord.z()) + 0.5f) * voxel_size};
}

errno_t self_check_partition_names()
{
    if (partition_name_for_point(MapPoint{0.1f, 0.1f, 0.1f}) != "partition_0_0_0")
    {
        std::cerr << "partition name self-check failed for the origin cell" << std::endl;
        return EINVAL;
    }
    if (partition_name_for_point(MapPoint{-0.01f, 0.1f, 0.1f}) != "partition_-1_0_0")
    {
        std::cerr << "partition name self-check failed for a negative cell" << std::endl;
        return EINVAL;
    }
    return 0;
}

LocalPartition &global_partition(const std::string &partition_id)
{
    const auto found = global_partitions.find(partition_id);
    if (found != global_partitions.end())
    {
        return found->second;
    }

    LocalPartition created;
    created.sdf = openvdb::FloatGrid::create(kTruncation);
    created.sdf->setName("sdf");
    created.sdf->setGridClass(openvdb::GRID_LEVEL_SET);
    created.sdf->setTransform(openvdb::math::Transform::createLinearTransform(kVoxelSize));
    created.weight = openvdb::FloatGrid::create(0.0f);
    created.weight->setName("weight");
    created.weight->setTransform(created.sdf->transform().copy());
    created.occupancy = openvdb::FloatGrid::create(0.0f);
    created.occupancy->setName("occupancy");
    created.occupancy->setTransform(openvdb::math::Transform::createLinearTransform(kOccupancyVoxelSize));
    const auto inserted = global_partitions.emplace(partition_id, created);
    return inserted.first->second;
}

void merge_distance(openvdb::FloatGrid::Accessor &sdf,
                    openvdb::FloatGrid::Accessor &weight,
                    const openvdb::Coord &coord,
                    float distance,
                    float sample_weight)
{
    if (!(sample_weight > 0.0f))
    {
        return;
    }
    const float previous_weight = weight.getValue(coord);
    if (!(previous_weight > 0.0f))
    {
        sdf.setValueOn(coord, distance);
        weight.setValueOn(coord, sample_weight);
        return;
    }
    const float updated_weight = previous_weight + sample_weight;
    const float blended = (sdf.getValue(coord) * previous_weight + distance * sample_weight) / updated_weight;
    sdf.setValueOn(coord, blended);
    weight.setValueOn(coord, updated_weight);
}

void merge_occupancy_value(openvdb::FloatGrid::Accessor &occupancy, const openvdb::Coord &coord, float sample)
{
    const float current = occupancy.getValue(coord);
    if (sample > 0.5f)
    {
        occupancy.setValueOn(coord, 1.0f);
        return;
    }
    if (sample < -0.5f && !(current > 0.5f) && !(current < -0.5f))
    {
        occupancy.setValueOn(coord, -1.0f);
    }
}

void merge_partition_identity(const std::string &partition_id, const LocalPartition &source)
{
    LocalPartition &destination = global_partition(partition_id);
    openvdb::FloatGrid::Accessor sdf = destination.sdf->getAccessor();
    openvdb::FloatGrid::Accessor weight = destination.weight->getAccessor();
    openvdb::FloatGrid::Accessor occupancy = destination.occupancy->getAccessor();
    for (auto iter = source.sdf->cbeginValueOn(); iter; ++iter)
    {
        const float sample_weight = source.weight->tree().getValue(iter.getCoord());
        merge_distance(sdf, weight, iter.getCoord(), iter.getValue(), sample_weight);
    }
    for (auto iter = source.occupancy->cbeginValueOn(); iter; ++iter)
    {
        merge_occupancy_value(occupancy, iter.getCoord(), iter.getValue());
    }
}

void merge_partition_transformed(const LocalPartition &source, const float matrix[16])
{
    for (auto iter = source.sdf->cbeginValueOn(); iter; ++iter)
    {
        const float sample_weight = source.weight->tree().getValue(iter.getCoord());
        if (!(sample_weight > 0.0f))
        {
            continue;
        }
        const MapPoint world = transform_point(matrix, center_for_coord(iter.getCoord(), kVoxelSize));
        LocalPartition &destination = global_partition(partition_name_for_point(world));
        openvdb::FloatGrid::Accessor sdf = destination.sdf->getAccessor();
        openvdb::FloatGrid::Accessor weight = destination.weight->getAccessor();
        merge_distance(sdf, weight, coord_for_point(world, kVoxelSize), iter.getValue(), sample_weight);
    }
    for (auto iter = source.occupancy->cbeginValueOn(); iter; ++iter)
    {
        const MapPoint world = transform_point(matrix, center_for_coord(iter.getCoord(), kOccupancyVoxelSize));
        LocalPartition &destination = global_partition(partition_name_for_point(world));
        openvdb::FloatGrid::Accessor occupancy = destination.occupancy->getAccessor();
        merge_occupancy_value(occupancy, coord_for_point(world, kOccupancyVoxelSize), iter.getValue());
    }
}

void merge_session_into_global(PhoneSession *session)
{
    for (const auto &entry : session->partitions)
    {
        if (matrix_is_identity(session->local_to_global))
        {
            merge_partition_identity(entry.first, entry.second);
        }
        else
        {
            merge_partition_transformed(entry.second, session->local_to_global);
        }
    }
    std::cout << "Merged session into global map (" << global_partitions.size() << " partitions)." << std::endl;
}

void consume_offline_queue()
{
    for (auto it = offline_sessions.begin(); it != offline_sessions.end();)
    {
        PhoneSession *session = it->get();
        if (!session->has_local_to_global)
        {
            std::cout << "Offline session has no local-to-global matrix; leaving it queued." << std::endl;
            ++it;
            continue;
        }
        merge_session_into_global(session);
        it = offline_sessions.erase(it);
    }
}

bool another_online_session_is_placed(const PhoneSession *self)
{
    for (const std::unique_ptr<PhoneSession> &session : online_sessions)
    {
        if (session.get() != self && session->has_local_to_global)
        {
            return true;
        }
    }
    return false;
}

void place_identity_if_map_empty(PhoneSession *session)
{
    if (session->has_local_to_global || !global_partitions.empty() || another_online_session_is_placed(session))
    {
        return;
    }
    write_identity(session->local_to_global);
    session->has_local_to_global = true;
    std::cout << "Session local-to-global is identity (global map empty)." << std::endl;
}

void disconnect_client(PhoneSession *session)
{
    if (session->handed_off)
    {
        return;
    }
    session->handed_off = true;

    std::error_code error;
    session->socket.close(error);

    for (auto it = online_sessions.begin(); it != online_sessions.end(); ++it)
    {
        if (it->get() != session)
        {
            continue;
        }
        const size_t partition_count = session->partitions.size();
        offline_sessions.splice(offline_sessions.end(), online_sessions, it);
        std::cout << "Offline session holds " << partition_count << " local partitions." << std::endl;
        consume_offline_queue();
        return;
    }
}

errno_t store_partition(PhoneSession *session, const std::vector<char> &payload)
{
    openvdb::GridPtrVecPtr grids;
    const errno_t read_error = read_grids_from_buffer(payload, grids);
    if (read_error != 0)
    {
        return read_error;
    }
    if (grids->size() != 3)
    {
        std::cerr << "partition payload does not contain three grids" << std::endl;
        return EINVAL;
    }

    LocalPartition partition;
    std::string partition_id;
    for (const openvdb::GridBase::Ptr &grid : *grids)
    {
        openvdb::StringMetadata::Ptr metadata = grid->getMetadata<openvdb::StringMetadata>("partition");
        if (!metadata || metadata->value().empty())
        {
            std::cerr << "grid is missing partition metadata" << std::endl;
            return EINVAL;
        }
        if (partition_id.empty())
        {
            partition_id = metadata->value();
        }
        else if (partition_id != metadata->value())
        {
            std::cerr << "grids in one payload name different partitions" << std::endl;
            return EINVAL;
        }

        openvdb::FloatGrid::Ptr float_grid = openvdb::gridPtrCast<openvdb::FloatGrid>(grid);
        if (!float_grid)
        {
            std::cerr << "partition grid is not a float grid" << std::endl;
            return EINVAL;
        }
        if (float_grid->getName() == "sdf")
        {
            partition.sdf = float_grid;
        }
        else if (float_grid->getName() == "weight")
        {
            partition.weight = float_grid;
        }
        else if (float_grid->getName() == "occupancy")
        {
            partition.occupancy = float_grid;
        }
    }

    if (!partition.sdf || !partition.weight || !partition.occupancy)
    {
        std::cerr << "partition is missing sdf, weight, or occupancy" << std::endl;
        return EINVAL;
    }

    session->partitions[partition_id] = partition;
    std::cout << "[partition] " << partition_id
              << " " << payload.size() << " bytes"
              << " sdf=" << partition.sdf->memUsage()
              << " weight=" << partition.weight->memUsage()
              << " occupancy=" << partition.occupancy->memUsage()
              << std::endl;
    return 0;
}


MapCell cell_for_point(MapPoint point, float spacing)
{
    return MapCell{static_cast<int>(std::floor(point.x / spacing)),
                   static_cast<int>(std::floor(point.y / spacing)),
                   static_cast<int>(std::floor(point.z / spacing))};
}

void collect_global_surface(std::vector<MapPoint> &points)
{
    std::unordered_set<MapCell, MapCellHash> seen;
    for (const auto &entry : global_partitions)
    {
        const LocalPartition &partition = entry.second;
        for (auto iter = partition.sdf->cbeginValueOn(); iter; ++iter)
        {
            if (std::fabs(iter.getValue()) > kVoxelSize)
            {
                continue;
            }
            if (!(partition.weight->tree().getValue(iter.getCoord()) > 0.0f))
            {
                continue;
            }
            const MapPoint point = center_for_coord(iter.getCoord(), kVoxelSize);
            if (!seen.insert(cell_for_point(point, kSampleSpacing)).second)
            {
                continue;
            }
            points.push_back(point);
            if (points.size() >= kMaxSamplePoints)
            {
                return;
            }
        }
    }
}

MapPoint centroid_of(const std::vector<MapPoint> &points)
{
    MapPoint sum;
    for (const MapPoint &point : points)
    {
        sum.x += point.x;
        sum.y += point.y;
        sum.z += point.z;
    }
    const float scale = 1.0f / static_cast<float>(points.size());
    sum.x *= scale;
    sum.y *= scale;
    sum.z *= scale;
    return sum;
}

float horizontal_angle(const std::vector<MapPoint> &points, MapPoint center)
{
    float cxx = 0;
    float cxz = 0;
    float czz = 0;
    for (const MapPoint &point : points)
    {
        const float dx = point.x - center.x;
        const float dz = point.z - center.z;
        cxx += dx * dx;
        cxz += dx * dz;
        czz += dz * dz;
    }
    return 0.5f * std::atan2(2.0f * cxz, cxx - czz);
}

void gravity_alignment(MapPoint gravity, float matrix[16])
{
    write_identity(matrix);
    const float length = std::sqrt(gravity.x * gravity.x + gravity.y * gravity.y + gravity.z * gravity.z);
    if (!(length > 1.0e-4f))
    {
        return;
    }
    const MapPoint from{gravity.x / length, gravity.y / length, gravity.z / length};
    const MapPoint target{0, -1, 0};
    const float cosine = from.x * target.x + from.y * target.y + from.z * target.z;
    MapPoint axis{from.y * target.z - from.z * target.y,
                  from.z * target.x - from.x * target.z,
                  from.x * target.y - from.y * target.x};
    const float sine = std::sqrt(axis.x * axis.x + axis.y * axis.y + axis.z * axis.z);
    if (sine < 1.0e-5f)
    {
        if (cosine < 0)
        {
            matrix[5] = -1;
            matrix[10] = -1;
        }
        return;
    }
    axis.x /= sine;
    axis.y /= sine;
    axis.z /= sine;
    const float tilt = 1.0f - cosine;
    const float x = axis.x;
    const float y = axis.y;
    const float z = axis.z;
    matrix[0] = tilt * x * x + cosine;
    matrix[1] = tilt * x * y + sine * z;
    matrix[2] = tilt * x * z - sine * y;
    matrix[4] = tilt * x * y - sine * z;
    matrix[5] = tilt * y * y + cosine;
    matrix[6] = tilt * y * z + sine * x;
    matrix[8] = tilt * x * z + sine * y;
    matrix[9] = tilt * y * z - sine * x;
    matrix[10] = tilt * z * z + cosine;
}

void multiply_column_major(const float left[16], const float right[16], float out[16])
{
    for (int column = 0; column < 4; ++column)
    {
        for (int row = 0; row < 4; ++row)
        {
            out[column * 4 + row] = left[row] * right[column * 4]
                + left[4 + row] * right[column * 4 + 1]
                + left[8 + row] * right[column * 4 + 2]
                + left[12 + row] * right[column * 4 + 3];
        }
    }
}

void yaw_matrix(float yaw, MapPoint translation, float matrix[16])
{
    const float cosine = std::cos(yaw);
    const float sine = std::sin(yaw);
    for (int index = 0; index < 16; ++index)
    {
        matrix[index] = 0;
    }
    matrix[0] = cosine;
    matrix[2] = -sine;
    matrix[5] = 1;
    matrix[8] = sine;
    matrix[10] = cosine;
    matrix[12] = translation.x;
    matrix[13] = translation.y;
    matrix[14] = translation.z;
    matrix[15] = 1;
}

int alignment_inliers(const std::vector<MapPoint> &local_points,
                      const std::unordered_map<MapCell, MapPoint, MapCellHash> &global_buckets,
                      const float matrix[16])
{
    int inliers = 0;
    for (const MapPoint &local_point : local_points)
    {
        const MapPoint world = transform_point(matrix, local_point);
        const MapCell cell = cell_for_point(world, kAlignTolerance);
        bool matched = false;
        for (int dz = -1; dz <= 1 && !matched; ++dz)
        {
            for (int dy = -1; dy <= 1 && !matched; ++dy)
            {
                for (int dx = -1; dx <= 1; ++dx)
                {
                    const auto found = global_buckets.find(MapCell{cell.x + dx, cell.y + dy, cell.z + dz});
                    if (found == global_buckets.end())
                    {
                        continue;
                    }
                    const float offset_x = found->second.x - world.x;
                    const float offset_y = found->second.y - world.y;
                    const float offset_z = found->second.z - world.z;
                    const float distance = std::sqrt(offset_x * offset_x + offset_y * offset_y + offset_z * offset_z);
                    if (distance <= kAlignTolerance)
                    {
                        matched = true;
                        break;
                    }
                }
            }
        }
        if (matched)
        {
            ++inliers;
        }
    }
    return inliers;
}

bool align_points(const std::vector<MapPoint> &local_points, const std::vector<MapPoint> &global_points, float matrix[16])
{
    if (local_points.size() < 25 || global_points.size() < 25)
    {
        std::cerr << "placement sample has too few surface points to align" << std::endl;
        return false;
    }

    std::unordered_map<MapCell, MapPoint, MapCellHash> buckets;
    for (const MapPoint &point : global_points)
    {
        buckets.emplace(cell_for_point(point, kAlignTolerance), point);
    }

    const MapPoint local_center = centroid_of(local_points);
    const MapPoint global_center = centroid_of(global_points);
    const float local_angle = horizontal_angle(local_points, local_center);
    const float global_angle = horizontal_angle(global_points, global_center);
    const float candidate_yaws[] = {
        global_angle - local_angle,
        global_angle - local_angle + 3.14159265f,
        0,
        1.5707963f,
        3.14159265f,
        4.712389f,
    };

    int best_inliers = 0;
    float best_matrix[16] = {};
    for (const float yaw : candidate_yaws)
    {
        const float cosine = std::cos(yaw);
        const float sine = std::sin(yaw);
        const MapPoint rotated{cosine * local_center.x + sine * local_center.z,
                               local_center.y,
                               -sine * local_center.x + cosine * local_center.z};
        const MapPoint translation{global_center.x - rotated.x,
                                   global_center.y - rotated.y,
                                   global_center.z - rotated.z};
        float candidate[16];
        yaw_matrix(yaw, translation, candidate);
        const int inliers = alignment_inliers(local_points, buckets, candidate);
        if (inliers > best_inliers)
        {
            best_inliers = inliers;
            std::memcpy(best_matrix, candidate, sizeof(candidate));
        }
    }

    const int minimum_inliers = std::max(25, static_cast<int>(local_points.size() / 5));
    if (best_inliers < minimum_inliers)
    {
        std::cerr << "placement alignment matched " << best_inliers << " of " << local_points.size() << " points" << std::endl;
        return false;
    }

    std::memcpy(matrix, best_matrix, sizeof(best_matrix));
    std::cout << "Aligned session with " << best_inliers << " inliers, translation "
              << matrix[12] << " " << matrix[13] << " " << matrix[14] << std::endl;
    return true;
}

errno_t handle_placement_sample(PhoneSession *session, const std::vector<char> &payload)
{
    const size_t pose_bytes = sizeof(float) * 16;
    const size_t gravity_bytes = sizeof(float) * 3;
    if (payload.size() < sizeof(uint32_t) + pose_bytes + gravity_bytes)
    {
        std::cerr << "placement sample is too small" << std::endl;
        return EINVAL;
    }

    uint32_t count_network = 0;
    std::memcpy(&count_network, payload.data(), sizeof(count_network));
    const uint32_t point_count = ntohl(count_network);
    const size_t expected = sizeof(uint32_t) + pose_bytes + gravity_bytes + static_cast<size_t>(point_count) * gravity_bytes;
    if (point_count > kMaxSamplePoints || payload.size() != expected)
    {
        std::cerr << "placement sample size does not match its point count" << std::endl;
        return EINVAL;
    }

    float pose[16];
    float gravity[3];
    std::memcpy(pose, payload.data() + sizeof(uint32_t), pose_bytes);
    std::memcpy(gravity, payload.data() + sizeof(uint32_t) + pose_bytes, gravity_bytes);
    std::cout << "Placement sample camera " << pose[12] << " " << pose[13] << " " << pose[14]
              << " gravity " << gravity[0] << " " << gravity[1] << " " << gravity[2]
              << " points " << point_count << std::endl;

    if (session->has_local_to_global)
    {
        return 0;
    }

    place_identity_if_map_empty(session);
    if (session->has_local_to_global)
    {
        return 0;
    }
    if (global_partitions.empty())
    {
        std::cout << "Placement sample is waiting for a global map." << std::endl;
        return EAGAIN;
    }

    std::vector<MapPoint> local_points(point_count);
    const float *encoded = reinterpret_cast<const float *>(payload.data() + sizeof(uint32_t) + pose_bytes + gravity_bytes);
    float gravity_matrix[16];
    gravity_alignment(MapPoint{gravity[0], gravity[1], gravity[2]}, gravity_matrix);
    for (uint32_t index = 0; index < point_count; ++index)
    {
        const MapPoint local{encoded[index * 3], encoded[index * 3 + 1], encoded[index * 3 + 2]};
        local_points[index] = transform_point(gravity_matrix, local);
    }
    std::vector<MapPoint> global_points;
    collect_global_surface(global_points);
    float yaw_matrix_value[16];
    if (!align_points(local_points, global_points, yaw_matrix_value))
    {
        return EAGAIN;
    }
    multiply_column_major(yaw_matrix_value, gravity_matrix, session->local_to_global);
    session->has_local_to_global = true;
    return 0;
}

void handle_message_body(PhoneSession *session)
{
    uint32_t header_host = ntohl(session->id_buffer);
    switch (header_host)
    {
    case TEXT_MESSAGE:
        {
            std::string text(session->data.begin(), session->data.begin() + session->payload_bytes);
            std::cout << "RECEIVED MESSAGE: |" << text << "|" << std::endl;
            session_read(session);
            break;
        }
    case VDB_GRID:
        {
            std::vector<char> payload(session->data.begin(), session->data.begin() + session->payload_bytes);
            const errno_t error = store_partition(session, payload);
            if (error != 0)
            {
                std::cerr << "VDB_GRID decode failed: " << error << std::endl;
                disconnect_client(session);
                break;
            }
            session_read(session);
            break;
        }
    case PLACEMENT_SAMPLE:
        {
            std::vector<char> payload(session->data.begin(), session->data.begin() + session->payload_bytes);
            const errno_t error = handle_placement_sample(session, payload);
            if (error == EAGAIN)
            {
                session_read(session);
                break;
            }
            if (error != 0)
            {
                std::cerr << "placement sample failed: " << error << std::endl;
                disconnect_client(session);
                break;
            }
            send_placement_result(session);
            break;
        }
    default:
        {
            disconnect_client(session);
            break;
        }
    }
}


void read_message_body_handler(PhoneSession *session, const asio::error_code &error, std::size_t bytes_transferred)
{
    if (!error)
    {
        std::cout << "message body size: " << bytes_transferred << std::endl;
        handle_message_body(session);
    }
    else
    {
        disconnect_client(session);
    }
}

void read_message_size_handler(PhoneSession *session, const asio::error_code &error, std::size_t bytes_transferred)
{
    if (error)
    {
        disconnect_client(session);
        return;
    }

    uint32_t msg_size_host = ntohl(session->message_size);
    session->payload_bytes = msg_size_host;
    std::cout << "message size: " << msg_size_host << std::endl;

    if (msg_size_host >= MAX_MESSAGE_BYTES)
    {
        std::cout << "message exceeds " << MAX_MESSAGE_BYTES << " bytes... disconnecting!" << std::endl;
        disconnect_client(session);
        return;
    }

    if (msg_size_host == 0) 
    {
        handle_message_body(session);
        return;
    }

    async_read(session->socket, 
        asio::buffer(session->data, sizeof(char) * msg_size_host), 
        std::bind(read_message_body_handler, session, _1, _2));
}

void read_header_handler(PhoneSession *session, const asio::error_code &error, std::size_t bytes_transferred)
{
    if (error)
    {
        disconnect_client(session);
        return;
    }

    std::cout << "[HEADER] bytes read: " << bytes_transferred << std::endl;

    uint32_t header_host = ntohl(session->id_buffer);
    std::cout << "header type: " << header_host << std::endl;

    switch (header_host)
    {
    case TEXT_MESSAGE:
    case VDB_GRID:
    case PLACEMENT_SAMPLE:
        {
            async_read(session->socket, 
                asio::buffer(&session->message_size, sizeof(uint32_t)), 
                std::bind(read_message_size_handler, session, _1, _2));
            break;
        }
    default:
        {
            std::cout << "non-supported protocol... disconnecting!" << std::endl;
            disconnect_client(session);
            break;
        }
    }
}

void session_read(PhoneSession *session)
{
    // std::cout << "session_read: " << session->socket.remote_endpoint().address() << std::endl;

    // read the header:
    async_read(session->socket, 
        asio::buffer(&session->id_buffer, sizeof(uint32_t)),
        std::bind(read_header_handler, session, _1, _2));
}


void placement_write_handler(PhoneSession *session, const asio::error_code &error, std::size_t)
{
    if (error)
    {
        disconnect_client(session);
        return;
    }
    std::cout << "Sent local-to-global matrix." << std::endl;
    session_read(session);
}

void send_placement_result(PhoneSession *session)
{
    session->outgoing.resize(sizeof(uint32_t) * 2 + sizeof(session->local_to_global));
    const uint32_t header = htonl(static_cast<uint32_t>(PLACEMENT_RESULT));
    const uint32_t size = htonl(static_cast<uint32_t>(sizeof(session->local_to_global)));
    std::memcpy(session->outgoing.data(), &header, sizeof(header));
    std::memcpy(session->outgoing.data() + sizeof(header), &size, sizeof(size));
    std::memcpy(session->outgoing.data() + sizeof(header) + sizeof(size), session->local_to_global, sizeof(session->local_to_global));
    async_write(session->socket,
                asio::buffer(session->outgoing),
                std::bind(placement_write_handler, session, _1, _2));
}

void start_accept();

void accept_handler(const asio::error_code& error, asio::ip::tcp::socket socket)
{
    if (!error)
    {
        asio::error_code endpoint_error;
        const asio::ip::tcp::endpoint remote = socket.remote_endpoint(endpoint_error);
        if (endpoint_error)
        {
            std::cerr << "New connection, remote endpoint unavailable: " << endpoint_error.message() << std::endl;
        }
        else
        {
            std::cout << "New connection from: " << remote.address() << std::endl;
        }
        online_sessions.push_back(std::make_unique<PhoneSession>(std::move(socket)));
        PhoneSession *session = online_sessions.back().get();
        session->data.resize(MAX_MESSAGE_BYTES);
        place_identity_if_map_empty(session);
        session_read(session);
    }

    start_accept();
}

void start_accept()
{
    std::cout << "start_accept()" << std::endl;
    acceptor->async_accept(std::bind(accept_handler, _1, _2));

    // asio::ip::tcp::socket *socket = new asio::ip::tcp::socket(io_context);
    // // Session new_session = ;
    // sessions.push_back({ 
    //     .socket = socket,
    //     .id_buffer = 0 });
    // std::cout << "NEW SESSION: socket: " << (uintptr_t)sessions.back().socket << std::endl;
    // acceptor->async_accept(*socket, std::bind(accept_handler, &sessions.back(), _1));
}




int main(int argc, char **argv)
{
    openvdb::initialize();
    const errno_t name_error = self_check_partition_names();
    if (name_error != 0)
    {
        return name_error;
    }

    // test_grid = openvdb::FloatGrid::create();
    // openvdb::FloatGrid::TreeType& tree = test_grid->tree();
    // tree.setValue(openvdb::Coord(0, 0, 0), 1.0f);
    // tree.setValue(openvdb::Coord(1, 1, 1), 2.0f);
    // tree.setValue(openvdb::Coord(2, 2, 2), 3.0f);

    // if (write_grid_to_buffer(test_grid, grid_buffer))
    // {
    //     std::cout << "--> created a test grid with " << test_grid->memUsage() << " bytes." << std::endl;
    // }
    
    // // Read it back:
    // openvdb::FloatGrid::Ptr read_grid = read_grid_from_buffer(grid_buffer);
    // if (read_grid)
    // {
    //     std::cout << "--> read grid with " << openvdb::tools::memUsageIfLoaded(read_grid->tree()) << " bytes." << std::endl;
    // }

    // std::istringstream istr(std::string(grid_buffer.begin(), grid_buffer.end()), std::ios_base::binary);
    // openvdb::GridPtrVecPtr gridsRead = openvdb::io::Stream(istr).getGrids();
    // if (!gridsRead || gridsRead->empty())
    // {
    //     std::cerr << "ERROR: No grids were read back!" << std::endl;
    // }
    // else
    // {
    //     openvdb::FloatGrid::Ptr gridRead = openvdb::gridPtrCast<openvdb::FloatGrid>((*gridsRead)[0]);

    //     if (test_grid == gridRead)
    //     {
    //         std::cout << "--> read back the same grid" << std::endl;
    //     }
    // }


    // io_context = new asio::io_context();
    acceptor = new asio::ip::tcp::acceptor(io_context);
    asio::error_code listen_error;
    acceptor->open(asio::ip::tcp::v4(), listen_error);
    if (listen_error)
    {
        std::cerr << "acceptor open failed: " << listen_error.message() << std::endl;
        return listen_error.value();
    }
    acceptor->set_option(asio::socket_base::reuse_address(true), listen_error);
    if (listen_error)
    {
        std::cerr << "acceptor reuse_address failed: " << listen_error.message() << std::endl;
        return listen_error.value();
    }
    acceptor->bind(asio::ip::tcp::endpoint(asio::ip::tcp::v4(), 47777), listen_error);
    if (listen_error)
    {
        std::cerr << "bind 47777 failed: " << listen_error.message() << std::endl;
        return listen_error.value();
    }
    acceptor->listen(asio::socket_base::max_listen_connections, listen_error);
    if (listen_error)
    {
        std::cerr << "listen failed: " << listen_error.message() << std::endl;
        return listen_error.value();
    }

    start_accept();

    io_context.run();

    std::cout << "server exiting..." << std::endl;
    
    free(acceptor);
    // free(io_context);

    // for (size_t i = 0, iCount = sessions.size(); i < iCount; ++i)
    // {
    //     if (sessions[i].socket)
    //     {
    //         free(sessions[i].socket);
    //     }
    // }

    return 0;
}