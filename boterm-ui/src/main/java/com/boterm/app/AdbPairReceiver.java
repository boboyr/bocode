package com.boterm.app;

import android.app.RemoteInput;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.os.Bundle;

/** 接收通知栏远程输入（配对码）并把结果交给 AdbPairManager。 */
public final class AdbPairReceiver extends BroadcastReceiver {

    @Override
    public void onReceive(Context context, Intent intent) {
        if (intent == null) {
            return;
        }
        if (AdbPairManager.ACTION_RETRY.equals(intent.getAction())) {
            AdbPairManager.retry(context);
            return;
        }
        if (!AdbPairManager.ACTION_REPLY.equals(intent.getAction())) {
            return;
        }
        final Bundle results = RemoteInput.getResultsFromIntent(intent);
        CharSequence code =
                results != null ? results.getCharSequence(AdbPairManager.KEY_PAIR_CODE) : null;
        if (code == null) {
            // am broadcast --es pair_code 123456（命令行/自动化测试入口）
            code = intent.getStringExtra("pair_code");
        }
        AdbPairManager.pairCodeReceived(context, code != null ? code.toString() : "");
    }
}