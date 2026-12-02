package com.park10.iot

import com.google.firebase.auth.FirebaseAuth
import com.google.firebase.database.DataSnapshot
import com.google.firebase.database.DatabaseError
import com.google.firebase.database.DatabaseReference
import com.google.firebase.database.FirebaseDatabase
import com.google.firebase.database.ServerValue
import com.google.firebase.database.ValueEventListener
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.tasks.await
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONObject

class ParkingData(private val evaluate: (String) -> Unit) {
    private val database by lazy { FirebaseDatabase.getInstance() }
    private val subscriptions = mutableListOf<Pair<DatabaseReference, ValueEventListener>>()
    private val sensors = arrayOfNulls<Boolean>(10)
    private val overrides = arrayOfNulls<String>(10)
    private val overridesLoaded = BooleanArray(10)
    private var signedInUid: String? = null
    private var heartbeat: Long? = null
    private var serverOffset = 0L
    private var connected = false
    private var denied = false

    fun syncUser(uid: String?) {
        if (signedInUid == uid) {
            publish()
            return
        }
        close()
        signedInUid = uid
        publish()
        if (uid == null) return

        watch(".info/connected") { connected = it.value == true }
        watch(".info/serverTimeOffset") { serverOffset = (it.value as? Number)?.toLong() ?: 0L }
        watch("parking/status/latido") { heartbeat = (it.value as? Number)?.toLong() }
        for (index in sensors.indices) {
            val spot = "parking/spots/" + (index + 1).toString().padStart(2, '0')
            watch("$spot/sensor") { sensors[index] = it.value as? Boolean }
            watch("$spot/manual") {
                overrides[index] = it.value as? String
                overridesLoaded[index] = true
            }
        }
    }

    fun close() {
        for ((ref, listener) in subscriptions) ref.removeEventListener(listener)
        subscriptions.clear()
        signedInUid = null
        sensors.fill(null)
        overrides.fill(null)
        overridesLoaded.fill(false)
        heartbeat = null
        serverOffset = 0L
        connected = false
        denied = false
    }

    suspend fun fetchTicket(ticketId: String, requestId: Int) {
        val uid = FirebaseAuth.getInstance().currentUser?.uid
        var ticket: JSONObject? = null
        val error = if (uid == null) {
            "Inicia sesión con Google para consultar el ticket."
        } else {
            try {
                val snapshot = withTimeoutOrNull(8000) {
                    database.getReference("parking/tickets/$ticketId").get().await()
                }
                if (FirebaseAuth.getInstance().currentUser?.uid != uid) {
                    "La sesión cambió. Vuelve a consultar el ticket."
                } else if (snapshot == null) {
                    "Firebase no respondió. Verifica tu conexión."
                } else if (!snapshot.exists()) {
                    "Ticket no encontrado en Firebase."
                } else {
                    ticket = JSONObject()
                    for (field in listOf("id", "spot", "entryTime", "status", "hourlyRate", "paidAt", "exitDeadline", "totalPaid")) {
                        ticket.put(field, snapshot.child(field).value)
                    }
                    ""
                }
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                "No se pudo consultar ese folio en Firebase. Verifica el código y la conexión."
            }
        }
        evaluate("window.completeFirebaseTicket?.($requestId, ${ticket ?: JSONObject.NULL}, ${JSONObject.quote(error)})")
    }

    suspend fun exitTicket(ticketId: String, action: String) {
        val uid = FirebaseAuth.getInstance().currentUser?.uid
        var state = "unavailable"
        var note = "Inicia sesión con Google para solicitar la salida."
        if (uid != null && connected) {
            try {
                val result = withTimeoutOrNull(9000) {
                    val parking = database.getReference("parking")
                    val request = parking.child("exit_requests").child(ticketId)
                    when (action) {
                        "request" -> request.setValue(mapOf(
                            "uid" to uid, "state" to "requested", "requestedAt" to ServerValue.TIMESTAMP
                        )).await()
                        "open" -> parking.updateChildren(mapOf(
                            "exit_requests/$ticketId/state" to "used",
                            "commands/gate_salida" to mapOf(
                                "trigger" to true, "timestamp" to (System.currentTimeMillis() + serverOffset),
                                "exitTicket" to ticketId, "exitUid" to uid
                            )
                        )).await()
                    }
                    val snapshot = request.get().await()
                    val rawState = snapshot.child("state").value as? String ?: "new"
                    val approvedAt = (snapshot.child("approvedAt").value as? Number)?.toLong() ?: 0
                    val now = System.currentTimeMillis() + serverOffset
                    val current = if (rawState == "approved" && now - approvedAt >= 120000) "expired" else rawState
                    val details = when (current) {
                        "requested" -> "Esperando autorización del operador."
                        "approved" -> "Salida autorizada por dos minutos. Pulsa al llegar a la pluma."
                        "expired" -> "La autorización venció. Pide al operador que la renueve."
                        "used" -> {
                            val gate = runCatching { parking.child("commands/gate_salida").get().await() }.getOrNull()
                            if (gate?.child("exitTicket")?.value == ticketId &&
                                gate.child("resultado").value in listOf("ok", "abierta")
                            ) "El ESP32 confirmó la apertura." else "Orden enviada. Esperando confirmación del ESP32."
                        }
                        else -> "Solicita la salida cuando estés listo."
                    }
                    current to details
                }
                if (result != null && FirebaseAuth.getInstance().currentUser?.uid == uid) {
                    state = result.first
                    note = result.second
                } else {
                    note = "Firebase no confirmó la operación. Vuelve a consultar el estado."
                }
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                note = if (action == "open") "La pluma no aceptó la orden. Comprueba la autorización o consulta al operador."
                    else "No se pudo consultar la salida. Verifica tu conexión y tu ticket."
            }
        } else if (uid != null) {
            note = "Sin conexión con Firebase."
        }
        evaluate("window.updateExitRequest?.(${JSONObject.quote(ticketId)}, ${JSONObject.quote(state)}, ${JSONObject.quote(note)})")
    }

    private fun watch(path: String, receive: (DataSnapshot) -> Unit) {
        val ref = database.getReference(path)
        val registrationUid = signedInUid
        val listener = object : ValueEventListener {
            override fun onDataChange(snapshot: DataSnapshot) {
                if (signedInUid != registrationUid) return
                receive(snapshot)
                publish()
            }

            override fun onCancelled(error: DatabaseError) {
                if (signedInUid != registrationUid) return
                denied = true
                publish()
            }
        }
        subscriptions.add(ref to listener)
        ref.addValueEventListener(listener)
    }

    private fun publish() {
        val spots = JSONObject()
        for (index in sensors.indices) {
            if (!overridesLoaded[index]) continue
            val status = when (overrides[index]) {
                "libre", "ocupado", "mantenimiento" -> overrides[index]
                else -> sensors[index]?.let { if (it) "ocupado" else "libre" }
            }
            if (status != null) spots.put((index + 1).toString().padStart(2, '0'), status)
        }
        val state = JSONObject()
            .put("signedIn", signedInUid != null)
            .put("connected", connected)
            .put("denied", denied)
            .put("heartbeat", heartbeat ?: JSONObject.NULL)
            .put("offset", serverOffset)
            .put("spots", spots)
        evaluate("window.updateParkingFromFirebase?.($state)")
    }
}
