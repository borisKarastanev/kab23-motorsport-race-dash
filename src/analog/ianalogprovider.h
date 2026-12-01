#pragma once

#include "src/analog/analogscaling.h"
#include <QObject>

// Source of raw analog samples (6 channels of oversampled ADC counts). The
// Arduino bridge and the mock both implement this, so AnalogModel decodes
// identically in both modes — the same split as ICanProvider.
class IAnalogProvider : public QObject {
    Q_OBJECT
public:
    explicit IAnalogProvider(QObject *parent = nullptr) : QObject(parent) {}
    virtual ~IAnalogProvider() = default;

    virtual void start() = 0;
    virtual void stop() = 0;
    // Hardware providers only touch the bus while enabled (an analog gauge is
    // in use), so a dash without a bridge never opens a stray serial device.
    // The mock ignores it.
    virtual void setEnabled(bool) {}

signals:
    void sampleReady(const AnalogScaling::Sample &sample);
    // True while the bridge is delivering well-formed frames.
    void connectedChanged(bool connected);
};
