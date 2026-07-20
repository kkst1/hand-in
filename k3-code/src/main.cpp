#include <QApplication>
#include <QObject>

#include <iostream>
#include <string>

#include "dsp_engine.hpp"
#include "frame_dispatcher.hpp"
#include "lockfree_ring_buffer.hpp"
#include "persistence_worker.hpp"
#include "playback_bypass.hpp"
#include "shm_transport.hpp"
#include "types.hpp"
#include "ui_bridge.hpp"

int main(int argc, char* argv[]) {
    QApplication app(argc, argv);
    qRegisterMetaType<DspUiFrame>("DspUiFrame");

    AppConfig config {};

    SpscRingBuffer<AudioFramePtr> ingress_queue(config.ingress_capacity);
    SpscRingBuffer<AudioFramePtr> dsp_queue(config.ring_capacity);
    SpscRingBuffer<AudioFramePtr> persist_queue(config.ring_capacity);

    UiBridge ui;
    ui.setup();
    ui.show();

    SharedMemoryTransport transport(config, ingress_queue);
    if (!transport.initialize()) {
        std::cerr << "failed to initialize transport. check shm config." << std::endl;
        return 1;
    }

    FrameDispatcher dispatcher(ingress_queue, dsp_queue, persist_queue);

    PersistenceWorker persist_worker(config, persist_queue);
    if (!persist_worker.start()) {
        std::cerr << "failed to open persistence file: " << config.persist_path << std::endl;
        return 1;
    }

    DspEngineWorker dsp_worker(config, dsp_queue, &ui);

    // 反向启动: 消费者先就位，最后开水龙头
    dsp_worker.start();
    dispatcher.start();
    transport.start();

    if (argc > 1) {
        OfflineBypassPlayer player(config);
        const std::string wav = argv[1];
        if (!player.play_wav_file(wav)) {
            std::cerr << "offline bypass playback failed: " << wav << std::endl;
        }
    }

    QObject::connect(&app, &QCoreApplication::aboutToQuit, [&]() {
        transport.stop();
        dispatcher.stop();
        dsp_worker.stop();
        persist_worker.stop();
    });

    return app.exec();
}
