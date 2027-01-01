package zen.platform;

import android.app.NativeActivity;
import android.content.Context;
import android.text.Editable;
import android.text.InputType;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.BaseInputConnection;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputConnection;
import android.view.inputmethod.InputMethodManager;

/**
 * NativeActivity plus what a soft keyboard needs: a view it can edit. Text that a keyboard only commits (accents, swipe,
 * suggestions) makes no key event, so a plain NativeActivity never sees it.
 *
 * The way of SDL (android-project, SDLActivity.java and SDLInputConnection.java, SDLDummyEdit): an invisible focusable
 * view whose InputConnection keeps an Editable; after each change (SDLInputConnection.updateText) the difference with
 * what was already sent goes to C as deletions and text. Delete and Enter sent as key events reach the native input
 * queue on their own.
 */
public class ZenActivity extends NativeActivity {
    // Registered by backend_android.c. Called on the UI thread: the C side queues for main()'s thread.
    static native void nativeText(int deletes, String text);

    private Edit edit;

    // From main()'s thread.
    public void zenKeyboard(final boolean show) {
        runOnUiThread(new Runnable() {
            @Override
            public void run() {
                keyboard(show);
            }
        });
    }

    private void keyboard(boolean show) {
        InputMethodManager imm = (InputMethodManager) getSystemService(Context.INPUT_METHOD_SERVICE);
        if (show) {
            if (edit == null) {
                edit = new Edit(this);
                addContentView(edit, new ViewGroup.LayoutParams(1, 1));
            }
            edit.setVisibility(View.VISIBLE);
            edit.requestFocus();
            if (edit.connection != null) {
                // another field, or the caret moved: what was typed before is not to be edited any more
                edit.connection.reset();
                imm.restartInput(edit);
            }
            imm.showSoftInput(edit, 0);
        } else if (edit != null) {
            imm.hideSoftInputFromWindow(edit.getWindowToken(), 0);
            edit.setVisibility(View.GONE);
        }
    }

    private static final class Edit extends View {
        Connection connection;

        Edit(Context context) {
            super(context);
            setFocusable(true);
            setFocusableInTouchMode(true);
        }

        @Override
        public boolean onCheckIsTextEditor() {
            return true;
        }

        @Override
        public InputConnection onCreateInputConnection(EditorInfo info) {
            connection = new Connection(this);
            info.inputType = InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_FLAG_MULTI_LINE;
            info.imeOptions = EditorInfo.IME_FLAG_NO_EXTRACT_UI | EditorInfo.IME_FLAG_NO_FULLSCREEN;
            info.initialSelStart = info.initialSelEnd = connection.getEditable().length();
            return connection;
        }
    }

    private static final class Connection extends BaseInputConnection {
        // Something before the caret, so that a deletion is a change even when nothing was typed here.
        private static final String PAD = "\u200B\u200B";
        private String sent;
        private int batch;

        Connection(View view) {
            super(view, true);
            reset();
        }

        void reset() {
            Editable e = getEditable();
            removeComposingSpans(e);
            e.replace(0, e.length(), PAD);
            android.text.Selection.setSelection(e, e.length());
            sent = PAD;
        }

        private void sync() {
            if (batch > 0) return;
            Editable e = getEditable();
            String now = e.toString();
            int same = 0;
            while (same < sent.length() && same < now.length() && sent.charAt(same) == now.charAt(same)) same++;
            if (same > 0 && Character.isHighSurrogate(now.charAt(same - 1))) same--;
            int deletes = sent.codePointCount(same, sent.length());
            String added = now.substring(same).replace("\u200B", "");
            sent = now;
            if (deletes > 0 || added.length() > 0) nativeText(deletes, added);
            if (now.length() < PAD.length() && getComposingSpanStart(e) < 0) reset();
        }

        @Override
        public boolean beginBatchEdit() {
            batch++;
            return true;
        }

        @Override
        public boolean endBatchEdit() {
            if (batch > 0) batch--;
            sync();
            return batch > 0;
        }

        @Override
        public boolean commitText(CharSequence text, int cursor) {
            boolean ok = super.commitText(text, cursor);
            sync();
            return ok;
        }

        @Override
        public boolean setComposingText(CharSequence text, int cursor) {
            boolean ok = super.setComposingText(text, cursor);
            sync();
            return ok;
        }

        @Override
        public boolean deleteSurroundingText(int before, int after) {
            boolean ok = super.deleteSurroundingText(before, after);
            sync();
            return ok;
        }

        @Override
        public boolean performEditorAction(int action) {
            nativeText(0, "\n");
            return true;
        }
    }
}
