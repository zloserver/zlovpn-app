package com.zloserver.vpn.protocol

import android.os.Bundle

private const val SERVER_ID_KEY = "serverId"
private const val STATE_KEY = "state"

/**
 * Whether the VPN server answers. Keep synchronized with ServerCheck::State in core/serverCheck.h
 */
enum class ServerCheckState {
    // not checked in this connection
    UNKNOWN,
    // the first check goes on
    CHECKING,
    ANSWERED,
    // several times in a row, while the internet works
    NO_ANSWER,
    // nothing answers around the tunnel either, so nothing is known about the server
    NO_INTERNET
}

data class ServerCheckResult(val serverId: String = "", val state: ServerCheckState = ServerCheckState.UNKNOWN)

fun Bundle.putServerCheck(result: ServerCheckResult) {
    putString(SERVER_ID_KEY, result.serverId)
    putInt(STATE_KEY, result.state.ordinal)
}

fun Bundle.getServerCheck(): ServerCheckResult =
    ServerCheckResult(getString(SERVER_ID_KEY, ""), ServerCheckState.entries[getInt(STATE_KEY)])
