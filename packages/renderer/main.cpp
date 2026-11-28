#include "logging/logger.h"
#include "core/result.h"
#include "core/scope_exit.h"
#include <coroutine>
#include <print>
#include <chrono>

import cpu_scheduler;
import core.crash_handler;
import nova.di.injector;
import nova.platform.window;
import nova.render.control;
import nova.render.renderer;
import nova.render.frame;
import nova.render.color;

using scheduler_type = nova::cpu_scheduler<>;
using window_type = nova::platform::window;
using render_control_type = nova::render::render_control;

[[nodiscard]] window_type create_window() {
    return window_type { 
        {
            .title = "Nova",
            .size = {
                .width = 1600,
                .height = 900
            },
            .resizable = true
        }
    };
}

[[nodiscard]] render_control_type create_render_control(window_type& window) noexcept {
    return render_control_type {
        window.framebuffer_size()
    };
}

using application = nova::ioc::injector<
    nova::ioc::from_factory<window_type, create_window>,
    nova::ioc::from_factory<
        render_control_type,
        create_render_control,
        window_type
    >,
    nova::ioc::use<scheduler_type>
>;

nova::coro::task<nova::result<nova::ok>> render_main(
    nova::cpu_scheduler<>& scheduler,
    nova::render::render_control& control, 
    nova::platform::presentation_handle presentation
) {
    using clock = std::chrono::steady_clock;

    auto fps_window_start = clock::now();
    std::uint64_t frame_count = 0;

    auto extent = control.extent();

    while(extent.empty() && !control.stop_requested()) {
        co_await scheduler.yield();
        extent = control.extent();
    }

    if(control.stop_requested()) {
        co_return nova::ok{};
    }

    auto renderer_res = nova::render::renderer::create(
        scheduler,
        presentation,
        extent,
        {
            .clear_color = nova::graphics::colors::light_steel_blue
        }
    );

    if(!renderer_res) {
        co_return nova::err(std::move(renderer_res.error()));
    }

    auto renderer = std::move(*renderer_res);

    while(!control.stop_requested()) {
        extent = control.extent();

        if(extent.empty()) {
            co_await scheduler.yield();
            continue;
        }

        auto frame = renderer.begin_frame();
        using nova::render::position3;

        frame.reserve_lines(16);

        frame.draw_line(
            position3{-0.9f, 0.8f, 0.0f},
            position3{0.9f, 0.8f, 0.0f},
            nova::graphics::colors::white,
            0.5f
        );

        frame.draw_line(
            position3{-0.9f, 0.6f, 0.0f},
            position3{0.9f, 0.6f, 0.0f},
            nova::graphics::colors::white,
            1.0f
        );

        frame.draw_line(
            position3{-0.9f, 0.4f, 0.0f},
            position3{0.9f, 0.4f, 0.0f},
            nova::graphics::colors::white,
            1.5f
        );

        frame.draw_line(
            position3{-0.9f, 0.2f, 0.0f},
            position3{0.9f, 0.2f, 0.0f},
            nova::graphics::colors::white,
            2.0f
        );

        frame.draw_line(
            position3{-0.9f, 0.0f, 0.0f},
            position3{0.9f, 0.0f, 0.0f},
            nova::graphics::colors::medium_slate_blue,
            4.0f
        );

        frame.draw_line(
            position3{-0.9f, -0.3f, 0.0f},
            position3{0.9f, -0.8f, 0.0f},
            nova::graphics::colors::tomato,
            6.0f
        );

        frame.draw_line(
            position3{-0.9f, -0.8f, 0.0f},
            position3{0.9f, -0.3f, 0.0f},
            nova::graphics::colors::medium_aqua_marine,
            10.0f
        );

        frame.draw_line(
            position3{0.0f, -0.9f, 0.0f},
            position3{0.0f, 0.9f, 0.0f},
            nova::graphics::colors::cornflower_blue,
            2.0f
        );
        auto render_res = co_await renderer.render(std::move(frame));

        if(!render_res) {
            co_return nova::err(std::move(render_res.error()));
        }

        ++frame_count;

        const auto now = clock::now();
        const auto elapsed = now - fps_window_start;

        if(elapsed >= std::chrono::seconds{5}) {
            const auto seconds = std::chrono::duration<double>(elapsed).count();
            const auto fps = static_cast<double>(frame_count) / seconds;
            const auto frame_ms = 1000.0 / fps;

            nova::logger::info("FPS: {:.1f} | frame: {:.3f} ms", fps, frame_ms);

            frame_count = 0;
            fps_window_start = now;
        }

        if(*render_res == nova::render::frame_status::out_of_date) {
            auto resize_res = renderer.recreate_swapchain(presentation, control.extent());

            if(!resize_res) {
                co_return nova::err(std::move(resize_res.error()));
            }
        }
    }

    co_return nova::ok{};
}

int run_application() {
    nova::logger::info("Starting Nova renderer");

    application app;

    auto& scheduler = app.get<scheduler_type>();
    auto& window = app.get<window_type>();
    auto& render_control = app.get<render_control_type>();

    nova::logger::info("Scheduler initialized with {} workers", scheduler.worker_count());
    nova::logger::info("Platform window initialized");

    auto render_future = scheduler.submit(render_main(scheduler, render_control, window.presentation()));

    const nova::scope_exit render_shutdown{
        [&]() noexcept {
            render_control.request_stop();

            if(render_future.valid()) {
                render_future.wait();
            }

            scheduler.shutdown();
        }
    };

    while(!window.should_close()) {
        window.wait_events();
        render_control.set_extent(window.framebuffer_size());
    }

    render_control.request_stop();

    auto render_result = render_future.get();

    if(!render_result) {
        nova::logger::fatal("Render thread failed: {}", render_result.error());
        return EXIT_FAILURE;
    }

    nova::logger::info("Shutting down Nova renderer");
    return EXIT_SUCCESS;
}

int main() {
    const auto crash_handler_result = nova::crash::install();

    if(!crash_handler_result.has_value()) {
        std::println(stderr, "Failed to install crash handler: error={}, errno={}",
            static_cast<int>(crash_handler_result.error().code),
            crash_handler_result.error().system_error
        );
        return EXIT_FAILURE;
    }

    nova::logger::init();
    const nova::scope_exit logger_shutdown{ []() noexcept { nova::logger::shutdown(); } };

    try {
        return run_application();
    }
    catch(const std::exception& exception) {
        nova::logger::fatal("Fatal renderer error: {}", exception.what());
        return EXIT_FAILURE;
    }
    catch(...) {
        nova::logger::fatal("Fatal renderer error: unknown exception");
        return EXIT_FAILURE;
    }
}
