/*
* Copyright (C) 2013 The OmniROM Project
* Copyright (C) 2021 The dot OS Project
* Copyright (C) 2026 Lunaris AOSP
*
* This program is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 2 of the License, or
* (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program. If not, see <http://www.gnu.org/licenses/>.
*
*/
package org.lunaris.device.DeviceExtras;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import androidx.preference.PreferenceManager;
import org.lunaris.device.DeviceExtras.kcal.KcalSettings;

public class Startup extends BroadcastReceiver {

    @Override
    public void onReceive(final Context context, final Intent bootintent) {
        final String action = bootintent != null ? bootintent.getAction() : null;
        SharedPreferences sharedPrefs = PreferenceManager.getDefaultSharedPreferences(context);

        if (Intent.ACTION_BOOT_COMPLETED.equals(action)) {
            boolean enabled = sharedPrefs.getBoolean(DeviceExtras.KEY_OTG_SWITCH, false);
            if (OTGModeSwitch.isSupported() && enabled) {
                OTGModeSwitch.setEnabled(context, true);
            }
            return;
        }

        if (!Intent.ACTION_LOCKED_BOOT_COMPLETED.equals(action)) {
            return;
        }

        boolean thermalEnabled = sharedPrefs.getBoolean(DeviceExtras.KEY_THERMAL_LIMITER, false);
        if (ThermalLimiter.isSupported() && thermalEnabled) {
            ThermalLimiter.startMonitoring(context);
        }

        final PendingResult pending = goAsync();
        KcalSettings.restore(context, pending::finish);
    }

}
