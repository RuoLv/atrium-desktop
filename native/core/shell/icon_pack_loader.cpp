#include "shell/icon_pack_loader.h"

#include "log.h"

#include <winrt/base.h>

#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace atrium {

class IconPackLoader::Impl {
public:
    Impl(HWND ui, UINT readyMsg) : ui_(ui), readyMsg_(readyMsg), worker_([this] { Work(); }) {}
    ~Impl()
    {
        {
            std::lock_guard g(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable())
            worker_.join();
    }
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    uint64_t Request(const std::wstring& root, const std::wstring& id)
    {
        std::lock_guard g(mutex_);
        ++sequence_;
        pending_ = LoadRequest{root, id, sequence_};
        cv_.notify_one();
        return sequence_;
    }

    std::optional<Result> TakeResult()
    {
        std::lock_guard g(mutex_);
        if (!result_)
            return std::nullopt;
        Result result = std::move(*result_);
        result_.reset();
        return result;
    }

private:
    struct LoadRequest {
        std::wstring root;
        std::wstring id;
        uint64_t sequence = 0;
    };

    void Work()
    {
        bool apartment = true;
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
        } catch (const winrt::hresult_error&) {
            apartment = false;
            Log(L"icons: the pack loader could not initialize COM");
        }
        for (;;) {
            LoadRequest request;
            {
                std::unique_lock g(mutex_);
                cv_.wait(g, [&] { return stop_ || pending_.has_value(); });
                if (stop_)
                    break;
                request = std::move(*pending_);
                pending_.reset();
            }
            Result result;
            result.sequence = request.sequence;
            result.id = request.id;
            if (!apartment) {
                result.error = L"The icon pack could not be read.";
            } else {
                result.pack = IconPack::Load(request.root, request.id, &result.error);
                if (!result.pack && result.error.empty())
                    result.error = L"The icon pack could not be read.";
            }
            {
                std::lock_guard g(mutex_);
                if (stop_)
                    break;
                result_ = std::move(result);
            }
            if (ui_)
                PostMessageW(ui_, readyMsg_, 0, 0);
        }
        if (apartment)
            winrt::uninit_apartment();
    }

    HWND ui_ = nullptr;
    UINT readyMsg_ = 0;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::optional<LoadRequest> pending_;
    std::optional<Result> result_;
    uint64_t sequence_ = 0;
    bool stop_ = false;
    std::thread worker_;
};

IconPackLoader::IconPackLoader(HWND ui, UINT readyMsg) : impl_(std::make_unique<Impl>(ui, readyMsg)) {}

IconPackLoader::~IconPackLoader() = default;

uint64_t IconPackLoader::Request(const std::wstring& root, const std::wstring& id) { return impl_->Request(root, id); }

std::optional<IconPackLoader::Result> IconPackLoader::TakeResult() { return impl_->TakeResult(); }

} // namespace atrium
