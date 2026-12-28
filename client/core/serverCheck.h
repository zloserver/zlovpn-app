#ifndef SERVERCHECK_H
#define SERVERCHECK_H

#include <QObject>

// "Connected" only means that the tunnel is up. Whether the server answers is found out by the process that holds the
// tunnel, as it works with the app closed too: ServerCheck.swift on iOS, ServerCheck.kt on Android. Not done on desktop.
namespace ServerCheck {
    Q_NAMESPACE

    // keep synchronized with ServerCheckState in ServerCheck.swift and ServerCheckState.kt
    enum class State {
        Unknown, // not checked in this connection
        Checking, // the first check goes on
        Answered,
        NoAnswer, // several times in a row, while the internet works
        NoInternet, // nothing answers around the tunnel either, so nothing is known about the server
    };
    Q_ENUM_NS(State)

    inline State fromCode(int code) {
        return code >= 0 && code <= static_cast<int>(State::NoInternet) ? static_cast<State>(code) : State::Unknown;
    }
}

#endif // SERVERCHECK_H
