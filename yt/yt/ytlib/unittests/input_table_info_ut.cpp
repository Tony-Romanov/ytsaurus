#include <yt/yt/ytlib/test_framework/test_connection.h>

#include <yt/yt/ytlib/table_client/helpers.h>

#include <yt/yt/ytlib/chunk_client/chunk_meta_extensions.h>
#include <yt/yt/ytlib/chunk_client/input_chunk.h>

#include <yt/yt/ytlib/cypress_client/rpc_helpers.h>

#include <yt/yt/ytlib/misc/memory_usage_tracker.h>

#include <yt/yt/ytlib/object_client/object_service_proxy.h>
#include <yt/yt/ytlib/object_client/proto/object_ypath.pb.h>

#include <yt/yt/client/chunk_client/config.h>
#include <yt/yt/client/object_client/helpers.h>
#include <yt/yt/client/table_client/schema.h>
#include <yt/yt/client/ypath/rich.h>

#include <yt/yt/core/concurrency/action_queue.h>

#include <yt/yt/core/rpc/message.h>
#include <yt/yt/core/rpc/service_detail.h>

#include <yt/yt/core/test_framework/framework.h>
#include <yt/yt/core/test_framework/test_proxy_service.h>

#include <yt/yt/core/ytree/fluent.h>

namespace NYT::NTableClient {
namespace {

using namespace NApi;
using namespace NChunkClient;
using namespace NConcurrency;
using namespace NObjectClient;
using namespace NRpc;
using namespace NYTree;

using NYT::ToProto;

////////////////////////////////////////////////////////////////////////////////

const NLogging::TLogger TestLogger("InputTableInfoTest");
const TCellTag PrimaryCellTag(0xf001);
const TCellTag SecondaryCellTag(0xf002);

class TMetadataService
    : public TServiceBase
{
public:
    struct TTable
    {
        TObjectId Id;
        TCellTag ExternalCellTag;
        int ChunkCount;
        bool Dynamic;
        TTransactionId ExternalTransactionId = TGuid::Create();
    };

    explicit TMetadataService(IInvokerPtr invoker)
        : TServiceBase(std::move(invoker), TObjectServiceProxy::GetDescriptor(), TestLogger)
    {
        RegisterMethod(RPC_SERVICE_METHOD_DESC(Execute));
    }

    void AddTable(const std::string& name, TCellTag cellTag, int chunkCount, bool dynamic = false)
    {
        Tables.emplace(name, TTable{
            .Id = MakeRandomId(EObjectType::Table, PrimaryCellTag),
            .ExternalCellTag = cellTag,
            .ChunkCount = chunkCount,
            .Dynamic = dynamic,
        });
    }

    THashMap<std::string, TTable> Tables;
    THashMap<std::string, std::vector<int>> BatchSizes;
    THashMap<std::string, std::vector<TTransactionId>> Transactions;
    std::optional<std::string> FailAttributesFor;

private:
    DECLARE_RPC_SERVICE_METHOD(NObjectClient::NProto, Execute)
    {
        const auto& attachments = context->RequestAttachments();
        std::vector<TSharedRefArray> requests;
        int offset = 0;
        for (auto partCount : request->part_counts()) {
            std::vector<TSharedRef> parts;
            for (int index = 0; index < partCount; ++index) {
                parts.push_back(attachments[offset++]);
            }
            requests.emplace_back(std::move(parts), TSharedRefArray::TMoveParts{});
        }

        // Return subresponses out of order, as real batch RPCs are allowed to do.
        std::optional<TCellTag> batchCellTag;
        for (int index = std::ssize(requests) - 1; index >= 0; --index) {
            const auto& message = requests[index];
            NRpc::NProto::TRequestHeader header;
            ASSERT_TRUE(TryParseRequestHeader(message, &header));
            const auto& method = header.method();
            if (index == 0) {
                BatchSizes[method].push_back(requests.size());
            }

            auto path = std::string(GetRequestTargetYPath(header));
            std::string name;
            if (method == "GetBasicAttributes") {
                name = path.substr(path.rfind('/') + 1);
                Transactions[name].push_back(NCypressClient::GetTransactionId(header));
            } else {
                for (const auto& [candidate, table] : Tables) {
                    if (path == Format("#%v", table.Id) || path == Format("#%v/@", table.Id)) {
                        name = candidate;
                        break;
                    }
                }
            }
            ASSERT_FALSE(name.empty());
            const auto& table = Tables.at(name);

            if (method == "GetBasicAttributes") {
                NObjectClient::NProto::TRspGetBasicAttributes response;
                ToProto(response.mutable_object_id(), table.Id);
                response.set_external_cell_tag(ToProto(table.ExternalCellTag));
                ToProto(response.mutable_external_transaction_id(), table.ExternalTransactionId);
                AddResponse(context, index, CreateResponseMessage(response));
                continue;
            }

            EXPECT_EQ(NCypressClient::GetTransactionId(header), table.ExternalTransactionId);
            if (batchCellTag) {
                EXPECT_EQ(*batchCellTag, table.ExternalCellTag);
            }
            batchCellTag = table.ExternalCellTag;

            if (method == "Get") {
                if (FailAttributesFor == name) {
                    AddResponse(context, index, CreateErrorResponseMessage(TError("Injected attribute failure")));
                    continue;
                }
                NYTree::NProto::TRspGet response;
                response.set_value(BuildYsonStringFluently()
                    .BeginMap()
                        .Item("chunk_count").Value(table.ChunkCount)
                        .Item("dynamic").Value(table.Dynamic)
                        .Item("schema").Value(New<TTableSchema>(std::vector{
                            TColumnSchema(name, EValueType::Int64),
                        }))
                    .EndMap().ToString());
                AddResponse(context, index, CreateResponseMessage(response));
            } else {
                ASSERT_EQ(method, "Fetch");
                NChunkClient::NProto::TReqFetch fetchRequest;
                ASSERT_TRUE(TryDeserializeProtoWithEnvelope(&fetchRequest, message[1]));
                EXPECT_FALSE(fetchRequest.fetch_all_meta_extensions());
                EXPECT_THAT(fetchRequest.extension_tags(), testing::Contains(
                    TProtoExtensionTag<NChunkClient::NProto::TMiscExt>::Value));
                EXPECT_THAT(fetchRequest.extension_tags(), testing::Contains(1234));
                ASSERT_EQ(fetchRequest.ranges_size(), 1);
                if (table.Dynamic) {
                    // Ordered dynamic tables must be fetched even with chunk_count = 0.
                    EXPECT_FALSE(fetchRequest.ranges(0).lower_limit().has_chunk_index());
                }
                NChunkClient::NProto::TRspFetch response;
                response.mutable_node_directory();
                auto* chunk = response.add_chunks();
                ToProto(chunk->mutable_chunk_id(), MakeRandomId(EObjectType::Chunk, table.ExternalCellTag));
                chunk->mutable_chunk_meta()->set_type(ToProto(EChunkType::Table));
                chunk->mutable_chunk_meta()->set_format(ToProto(EChunkFormat::TableUnversionedSchemalessHorizontal));
                chunk->mutable_chunk_meta()->mutable_extensions();
                AddResponse(context, index, CreateResponseMessage(response));
            }
        }
        context->Reply();
    }

    static void AddResponse(const TCtxExecutePtr& context, int index, const TSharedRefArray& message)
    {
        auto* subresponse = context->Response().add_subresponses();
        subresponse->set_index(index);
        subresponse->set_part_count(message.Size());
        subresponse->set_revision(1);
        for (const auto& part : message) {
            context->Response().Attachments().push_back(part);
        }
    }
};

////////////////////////////////////////////////////////////////////////////////

class TInputTableInfoTest
    : public ::testing::Test
{
protected:
    const TActionQueuePtr Queue_ = New<TActionQueue>("InputTableInfo");
    const TActionQueuePtr ServiceQueue_ = New<TActionQueue>("MetadataService");
    const TIntrusivePtr<TMetadataService> Service_ = New<TMetadataService>(ServiceQueue_->GetInvoker());
    NNative::IClientPtr Client_;

    void SetUp() override
    {
        auto connection = New<testing::NiceMock<TTestConnection>>(
            CreateTestChannelFactoryWithDefaultServices(IServicePtr(Service_)),
            NNodeTrackerClient::TNetworkPreferenceList{"default"},
            New<NNodeTrackerClient::TNodeDirectory>(),
            /*nodeStatusDirectory*/ nullptr,
            Queue_->GetInvoker(),
            /*nodeMemoryTracker*/ nullptr);
        ON_CALL(*connection, GetPrimaryMasterCellTag()).WillByDefault(testing::Return(PrimaryCellTag));
        Client_ = New<NNative::TClient>(connection, NNative::TClientOptions::FromUser("root"), nullptr);
    }

    void TearDown() override
    {
        Client_.Reset();
        ServiceQueue_->Shutdown(/*graceful*/ true);
        Queue_->Shutdown(/*graceful*/ true);
    }

    TFuture<std::vector<TInputTableInfo>> Collect(
        std::vector<NYPath::TRichYPath> paths,
        TTransactionId transactionId = {})
    {
        auto config = New<TFetchChunkSpecConfig>();
        config->MaxChunksPerFetch = 1;
        return BIND(
            &CollectInputTablesInfo,
            std::move(paths),
            Client_,
            NNodeTrackerClient::TNodeDirectoryPtr{},
            config,
            transactionId,
            std::vector<i32>{1234},
            TGetUserObjectBasicAttributesOptions{},
            TestLogger)
            .AsyncVia(Queue_->GetInvoker())
            .Run()
            .WithTimeout(TDuration::Seconds(30));
    }
};

TEST_F(TInputTableInfoTest, BatchesMetadataAndChunkSpecs)
{
    Service_->AddTable("a", PrimaryCellTag, 2);
    Service_->AddTable("empty", PrimaryCellTag, 0);
    Service_->AddTable("b", SecondaryCellTag, 1);
    Service_->AddTable("c", PrimaryCellTag, 1);
    auto transactionId = TGuid::Create();
    auto pathTransactionId = TGuid::Create();
    auto path = NYPath::TRichYPath::Parse("//tmp/a[#0:#1,#1:#2]");
    path.Attributes().Set("transaction_id", pathTransactionId);
    auto results = WaitFor(Collect({path, "//tmp/empty", "//tmp/b", "//tmp/c"}, transactionId))
        .ValueOrThrow();

    ASSERT_EQ(results.size(), 4u);
    EXPECT_EQ(results[0].Schema->Columns()[0].Name(), "a");
    EXPECT_EQ(results[1].Schema->Columns()[0].Name(), "empty");
    EXPECT_EQ(results[2].Schema->Columns()[0].Name(), "b");
    EXPECT_EQ(results[3].Schema->Columns()[0].Name(), "c");
    ASSERT_EQ(results[0].Chunks.size(), 4u);
    EXPECT_TRUE(results[1].Chunks.empty());
    ASSERT_EQ(results[2].Chunks.size(), 1u);
    ASSERT_EQ(results[3].Chunks.size(), 1u);
    EXPECT_EQ(results[0].Chunks[0]->GetRangeIndex(), 0);
    EXPECT_EQ(results[0].Chunks[2]->GetRangeIndex(), 1);
    EXPECT_THAT(Service_->BatchSizes["GetBasicAttributes"], testing::ElementsAre(4));
    EXPECT_THAT(Service_->BatchSizes["Get"], testing::UnorderedElementsAre(3, 1));
    EXPECT_THAT(Service_->BatchSizes["Fetch"], testing::UnorderedElementsAre(5, 1));
    EXPECT_THAT(Service_->Transactions["a"], testing::ElementsAre(pathTransactionId));
    EXPECT_THAT(Service_->Transactions["b"], testing::ElementsAre(transactionId));
}

TEST_F(TInputTableInfoTest, DuplicatePathsAndOrderedDynamicTable)
{
    Service_->AddTable("dynamic", PrimaryCellTag, 0, true);
    auto results = WaitFor(Collect({"//tmp/dynamic", "//tmp/dynamic"})).ValueOrThrow();
    ASSERT_EQ(results.size(), 2u);
    for (const auto& result : results) {
        EXPECT_TRUE(result.Dynamic);
        EXPECT_EQ(result.Chunks.size(), 1u);
    }
    EXPECT_THAT(Service_->BatchSizes["GetBasicAttributes"], testing::ElementsAre(2));
    EXPECT_THAT(Service_->BatchSizes["Get"], testing::ElementsAre(2));
    EXPECT_THAT(Service_->BatchSizes["Fetch"], testing::ElementsAre(2));
}

TEST_F(TInputTableInfoTest, AttributeFailure)
{
    Service_->AddTable("a", PrimaryCellTag, 1);
    Service_->AddTable("b", PrimaryCellTag, 1);
    Service_->FailAttributesFor = "b";
    auto result = WaitFor(Collect({"//tmp/a", "//tmp/b"}));
    ASSERT_FALSE(result.IsOK());
    EXPECT_TRUE(result.FindMatching([] (const TError& error) {
        return error.GetMessage() == "Injected attribute failure";
    }));
    EXPECT_TRUE(Service_->BatchSizes["Fetch"].empty());
}

TEST_F(TInputTableInfoTest, EmptyInput)
{
    EXPECT_TRUE(WaitFor(Collect({})).ValueOrThrow().empty());
    EXPECT_TRUE(Service_->BatchSizes.empty());
}

////////////////////////////////////////////////////////////////////////////////

} // namespace
} // namespace NYT::NTableClient
