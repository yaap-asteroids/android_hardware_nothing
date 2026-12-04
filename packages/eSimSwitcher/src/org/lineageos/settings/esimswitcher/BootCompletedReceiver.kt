/*
 * SPDX-FileCopyrightText: 2026 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.settings.device.esimswitcher

import android.content.BroadcastReceiver
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.util.Log

class BootCompletedReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) {
        Log.d(TAG, "Received boot completed intent")

        val hasEuicc =
            context.packageManager.hasSystemFeature(PackageManager.FEATURE_TELEPHONY_EUICC)

        setComponentEnabled(context, EsimSettingsActivity::class.java.name, hasEuicc)
        setEuiccAppEnabled(context, hasEuicc)

        if (hasEuicc) {
            EsimController.getInstance(context).init()
        }
    }

    // Google's eSIM app crashes on every boot when the phone has no eSIM.
    private fun setEuiccAppEnabled(context: Context, enabled: Boolean) {
        val newState =
            if (enabled) {
                PackageManager.COMPONENT_ENABLED_STATE_DEFAULT
            } else {
                PackageManager.COMPONENT_ENABLED_STATE_DISABLED
            }

        try {
            context.packageManager.setApplicationEnabledSetting(EUICC_PACKAGE, newState, 0)
        } catch (e: IllegalArgumentException) {
            Log.d(TAG, "$EUICC_PACKAGE is not installed")
        }
    }

    private fun setComponentEnabled(context: Context, component: String, enabled: Boolean) {
        val name = ComponentName(context, component)
        val pm = context.packageManager
        val newState =
            if (enabled) {
                PackageManager.COMPONENT_ENABLED_STATE_ENABLED
            } else {
                PackageManager.COMPONENT_ENABLED_STATE_DISABLED
            }

        if (pm.getComponentEnabledSetting(name) != newState) {
            pm.setComponentEnabledSetting(name, newState, PackageManager.DONT_KILL_APP)
        }
    }

    companion object {
        private const val TAG = "NothingEsimBootReceiver"
        private const val EUICC_PACKAGE = "com.google.android.euicc"
    }
}
