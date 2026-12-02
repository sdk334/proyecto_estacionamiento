package com.park10.iot

import android.Manifest
import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothSocket
import android.content.pm.PackageManager
import android.os.Build
import android.util.Base64
import android.view.WindowManager
import android.webkit.JavascriptInterface
import android.webkit.WebView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.ContextCompat
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.lifecycleScope
import com.google.firebase.auth.FirebaseAuth
import com.google.firebase.database.DatabaseReference
import com.google.firebase.database.FirebaseDatabase
import com.google.firebase.database.DataSnapshot
import com.google.firebase.database.DatabaseError
import com.google.firebase.database.ValueEventListener
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.tasks.await
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONArray
import org.json.JSONObject
import java.io.IOException
import java.util.UUID
import kotlin.coroutines.EmptyCoroutineContext
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

class MobileTicketPrinter(
    private val activity: MainActivity,
    private val webView: WebView,
    private val appUrl: String
) {
    private val jobs by lazy { FirebaseDatabase.getInstance().getReference("parking/print_jobs") }
    private val pending by lazy { jobs.orderByChild("state").equalTo("pending") }
    private val bluetooth get() = activity.getSystemService(BluetoothManager::class.java)?.adapter
    private val printing = Mutex()
    private var address = ""
    private var automatic = false
    private var renderId: String? = null
    private var renderResult: CompletableDeferred<String>? = null
    private val wake = Channel<Unit>(Channel.CONFLATED)
    private var nextTicket: DataSnapshot? = null
    private var subscribedUid: String? = null
    private val auth by lazy { FirebaseAuth.getInstance() }
    private val signInListener = FirebaseAuth.AuthStateListener { updateSubscription() }
    private val queueListener = object : ValueEventListener {
        override fun onDataChange(snapshot: DataSnapshot) {
            if (subscribedUid == null) return
            nextTicket = snapshot.children.minByOrNull {
                (it.child("ticket/entryTime").value as? Number)?.toLong() ?: Long.MAX_VALUE
            }
            wake.trySend(Unit)
        }

        override fun onCancelled(error: DatabaseError) {
            nextTicket = null
            status("La cuenta necesita permiso de operador para recibir tickets.")
        }
    }
    private val serialPort = UUID.fromString("00001101-0000-1000-8000-00805f9b34fb")

    private val permission = activity.registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
        if (granted) sendDevices() else status("Activa el permiso de dispositivos cercanos para usar la impresora.")
    }

    init {
        activity.lifecycle.addObserver(object : DefaultLifecycleObserver {
            override fun onResume(owner: LifecycleOwner) = updateSubscription()
            override fun onPause(owner: LifecycleOwner) = unsubscribe()
            override fun onDestroy(owner: LifecycleOwner) {
                unsubscribe()
                auth.removeAuthStateListener(signInListener)
            }
        })
        auth.addAuthStateListener(signInListener)
        activity.lifecycleScope.launch {
            while (isActive) {
                val ticket = nextTicket
                if (ticket == null) wake.receive()
                else {
                    printNext(ticket)
                    // Si la impresora estaba apagada, vuelve a intentar sin consultar Firebase.
                    withTimeoutOrNull(3500) { wake.receive() }
                }
            }
        }
    }

    private fun unsubscribe() {
        if (subscribedUid != null) pending.removeEventListener(queueListener)
        subscribedUid = null
        nextTicket = null
    }

    private fun updateSubscription() {
        val uid = auth.currentUser?.uid.takeIf { automatic && activity.lifecycle.currentState.isAtLeast(Lifecycle.State.RESUMED) }
        if (subscribedUid == uid) return
        unsubscribe()
        if (uid != null) {
            subscribedUid = uid
            pending.addValueEventListener(queueListener)
        }
    }

    @JavascriptInterface
    fun configure(device: String, enabled: Boolean) = onPage {
        address = device.takeIf(BluetoothAdapter::checkBluetoothAddress).orEmpty()
        automatic = enabled && address.isNotEmpty()
        val keepAwake = WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON
        if (automatic) activity.window.addFlags(keepAwake) else activity.window.clearFlags(keepAwake)
        updateSubscription()
        if (automatic && auth.currentUser == null) status("Inicia sesión con la cuenta de operador para recibir tickets.")
    }

    @JavascriptInterface
    fun listDevices() = onPage {
        if (canConnect()) sendDevices() else permission.launch(Manifest.permission.BLUETOOTH_CONNECT)
    }

    @JavascriptInterface
    fun submitPrintData(id: String, encoded: String) = onPage {
        if (renderId == id) renderResult?.complete(encoded)
    }

    @JavascriptInterface
    fun printTest(device: String, encoded: String) = onPage {
        if (!canConnect()) {
            status("Concede el permiso Bluetooth y vuelve a imprimir la prueba.")
            permission.launch(Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            activity.lifecycleScope.launch {
                printing.withLock {
                    try {
                        val bytes = decode(encoded)
                        val socket = connect(device)
                        try {
                            socketOperation(socket, 15000) { send(socket, bytes) }
                        } finally {
                            closeSocket(socket)
                        }
                        status("Ticket de prueba enviado a la impresora.")
                    } catch (e: CancellationException) {
                        throw e
                    } catch (_: Exception) {
                        status("No se pudo imprimir. Verifica que la impresora esté encendida y emparejada.")
                    }
                }
            }
        }
    }

    private suspend fun printNext(request: DataSnapshot) = printing.withLock {
        val uid = subscribedUid ?: return@withLock
        if (request.key != nextTicket?.key) return@withLock
        if (!canConnect()) {
            status("Concede el permiso Bluetooth desde Ajustes de impresión.")
            return@withLock
        }
        val device = address
        val id = request.key ?: return@withLock
        val ticket = request.child("ticket")
        val json = JSONObject()
            .put("id", ticket.child("id").value)
            .put("spot", ticket.child("spot").value)
            .put("entryTime", ticket.child("entryTime").value)
            .put("hourlyRate", ticket.child("hourlyRate").value)
        try {
            val bytes = decode(render(id, json))
            val socket = connect(device)
            try {
                if (!automatic || address != device || subscribedUid != uid || request.key != nextTicket?.key) {
                    return@withLock
                }
                val job = jobs.child(id)
                if (!claim(job, uid)) return@withLock
                if (nextTicket?.key == id) nextTicket = null
                var sent = false
                try {
                    socketOperation(socket, 15000) { send(socket, bytes) }
                    sent = true
                } finally {
                    // Tras comenzar a escribir, un fallo puede haber dejado papel impreso.
                    job.child("state").setValue(if (sent) "sent" else "review")
                    status(if (sent) "Ticket #$id enviado por Bluetooth."
                        else "Envío interrumpido para #$id. Revisa si salió el ticket antes de repetirlo.")
                }
            } finally {
                closeSocket(socket)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (_: Exception) {
            if (nextTicket?.key == id) status("Ticket #$id pendiente. Reintentando conexión con la impresora.")
        }
    }

    private suspend fun claim(job: DatabaseReference, uid: String): Boolean = try {
        val update = job.updateChildren(mapOf("state" to "printing", "claimUid" to uid))
        val confirmed = withTimeoutOrNull(6000) { update.await(); true } ?: false
        if (!confirmed) {
            update.addOnSuccessListener { job.child("state").setValue("review") }
            status("Firebase no confirmó la orden. Verifica la conexión.")
        }
        confirmed
    } catch (e: CancellationException) {
        throw e
    } catch (_: Exception) {
        false
    }

    private suspend fun render(id: String, ticket: JSONObject): String {
        val result = CompletableDeferred<String>()
        renderId = id
        renderResult = result
        try {
            evaluate("window.renderParkingPrintJob?.(${JSONObject.quote(id)}, $ticket)")
            return withTimeoutOrNull(5000) { result.await() }.orEmpty()
        } finally {
            renderId = null
            renderResult = null
        }
    }

    private fun canConnect() = Build.VERSION.SDK_INT < Build.VERSION_CODES.S ||
        ContextCompat.checkSelfPermission(activity, Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED

    @SuppressLint("MissingPermission")
    private fun sendDevices() {
        if (!canConnect()) return
        val adapter = bluetooth
        val devices = JSONArray()
        if (adapter?.isEnabled == true) {
            for (d in adapter.bondedDevices) {
                devices.put(JSONObject().put("name", d.name ?: d.address).put("address", d.address))
            }
        }
        evaluate("window.showPrinterDevices?.($devices)")
        if (devices.length() == 0) status("Enciende Bluetooth y empareja la impresora en Ajustes de Android.")
    }

    @SuppressLint("MissingPermission")
    private suspend fun connect(device: String): BluetoothSocket {
        if (!canConnect()) throw IOException("Permiso Bluetooth requerido")
        val adapter = bluetooth ?: throw IOException("Bluetooth no disponible")
        if (!adapter.isEnabled) throw IOException("Bluetooth apagado")
        val paired = adapter.bondedDevices.firstOrNull { it.address == device } ?: throw IOException("Impresora sin emparejar")
        val socket = paired.createRfcommSocketToServiceRecord(serialPort)
        try {
            socketOperation(socket, 8000) { socket.connect() }
            return socket
        } catch (e: Exception) {
            closeSocket(socket)
            throw e
        }
    }

    private fun closeSocket(socket: BluetoothSocket) {
        Dispatchers.IO.dispatch(EmptyCoroutineContext) { runCatching { socket.close() } }
    }

    private suspend fun socketOperation(socket: BluetoothSocket, timeout: Long, action: () -> Unit) {
        val finished = withTimeoutOrNull(timeout) {
            suspendCancellableCoroutine<Unit> { continuation ->
                continuation.invokeOnCancellation { closeSocket(socket) }
                Dispatchers.IO.dispatch(EmptyCoroutineContext) {
                    if (continuation.isActive) {
                        try {
                            action()
                            continuation.resume(Unit)
                        } catch (e: Exception) {
                            continuation.resumeWithException(e)
                        }
                    }
                }
            }
            true
        }
        if (finished != true) throw IOException("La impresora dejó de responder")
    }

    private fun decode(encoded: String): ByteArray {
        if (encoded.isBlank() || encoded.length > 32000) throw IOException("Datos de impresión inválidos")
        return Base64.decode(encoded, Base64.DEFAULT)
    }

    private fun send(socket: BluetoothSocket, bytes: ByteArray) {
        val stream = socket.outputStream
        for (offset in bytes.indices step 256) {
            stream.write(bytes, offset, minOf(256, bytes.size - offset))
            if (offset + 256 < bytes.size) Thread.sleep(35)
        }
        stream.flush()
        Thread.sleep(650)
    }

    private fun status(text: String) = evaluate("window.showPrinterStatus?.(${JSONObject.quote(text)})")

    private fun evaluate(script: String) {
        if (!activity.isDestroyed && webView.url == appUrl) webView.evaluateJavascript(script, null)
    }

    private fun onPage(action: () -> Unit) = activity.runOnUiThread {
        if (!activity.isDestroyed && webView.url == appUrl) action()
    }
}
