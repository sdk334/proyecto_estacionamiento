/**
 * PARK / 10 - Servicio de Sincronización en Tiempo Real con Firebase Realtime Database
 * Soporta conexión directa con Firebase (REST + WebSockets/EventSource)
 * y persistencia offline automática en localStorage.
 */

class FirebaseParkingService {
  constructor() {
    this.STORAGE_KEY_CONFIG = 'park10_firebase_config';
    
    // Configuración con el proyecto creado en la cuenta de Firebase del usuario
    this.defaultDatabaseUrl = 'https://park10-estacionamiento-default-rtdb.firebaseio.com';
    const savedUrl = localStorage.getItem(this.STORAGE_KEY_CONFIG);
    if (savedUrl && savedUrl.includes('park10-iot-31384')) {
      localStorage.removeItem(this.STORAGE_KEY_CONFIG);
      this.databaseUrl = this.defaultDatabaseUrl;
    } else {
      this.databaseUrl = savedUrl || this.defaultDatabaseUrl;
    }
    
    this.eventSources = {};
    this.isConnected = false;
  }

  /**
   * Configura la URL de la base de datos de Firebase
   */
  setDatabaseUrl(url) {
    if (!url) return;
    let cleanUrl = url.trim().replace(/\/$/, '');
    if (!cleanUrl.startsWith('http')) {
      cleanUrl = `https://${cleanUrl}.firebaseio.com`;
    }
    this.databaseUrl = cleanUrl;
    localStorage.setItem(this.STORAGE_KEY_CONFIG, cleanUrl);
    console.log('[Firebase] Conectado a:', this.databaseUrl);
  }

  /**
   * Obtiene la URL de un nodo de Firebase
   */
  getNodeUrl(path) {
    const cleanPath = path.startsWith('/') ? path : `/${path}`;
    return `${this.databaseUrl}${cleanPath}.json`;
  }

  /**
   * Consulta un ticket en Firebase en tiempo real
   */
  async fetchTicket(ticketId) {
    const cleanId = ticketId.replace(/^#/, '');
    try {
      const res = await fetch(this.getNodeUrl(`/parking/tickets/${cleanId}`));
      if (res.ok) {
        const data = await res.json();
        if (data) {
          this.isConnected = true;
          return data;
        }
      }
    } catch (e) {
      console.warn('[Firebase] Sin conexión en vivo a Firebase, usando datos locales:', e.message);
    }
    return null;
  }

  /**
   * Registra el pago del ticket en Firebase
   */
  async updateTicketPayment(ticketId, paymentData) {
    const cleanId = ticketId.replace(/^#/, '');
    const payload = {
      status: 'PAID',
      paidAt: paymentData.paidAt || Date.now(),
      exitDeadline: paymentData.exitDeadline || (Date.now() + 20 * 60 * 1000),
      totalPaid: paymentData.totalPaid || 20.00
    };

    try {
      const res = await fetch(this.getNodeUrl(`/parking/tickets/${cleanId}`), {
        method: 'PATCH',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(payload)
      });
      if (res.ok) {
        console.log('[Firebase] Pago registrado exitosamente en Firebase:', cleanId);
        return await res.json();
      }
    } catch (e) {
      console.warn('[Firebase] Error al guardar pago en Firebase:', e.message);
    }
    return payload;
  }

  /**
   * Obtiene todos los cajones actuales desde Firebase
   */
  async fetchSpots() {
    try {
      const res = await fetch(this.getNodeUrl('/parking/spots'));
      if (res.ok) {
        const data = await res.json();
        if (data) {
          this.isConnected = true;
          return data;
        }
      }
    } catch (e) {
      console.warn('[Firebase] Error obteniendo cajones:', e.message);
    }
    return null;
  }

  /**
   * Escucha cambios en tiempo real en los 10 cajones desde Firebase
   */
  listenToSpots(onUpdateCallback) {
    const spotsUrl = this.getNodeUrl('/parking/spots');

    const syncNow = async () => {
      const data = await this.fetchSpots();
      if (data) onUpdateCallback(data);
    };

    // Carga inicial inmediata
    syncNow();

    // Polling ligero de respaldo cada 2s para garantizar sincronización con hardware
    if (this.spotsPollingInterval) clearInterval(this.spotsPollingInterval);
    this.spotsPollingInterval = setInterval(syncNow, 2000);

    // Conexión en tiempo real con EventSource (SSE de Firebase: put y patch)
    try {
      if (window.EventSource) {
        if (this.eventSources['spots']) {
          this.eventSources['spots'].close();
        }

        const es = new EventSource(spotsUrl);
        es.addEventListener('put', (event) => {
          try {
            const parsed = JSON.parse(event.data);
            if (parsed && parsed.data) {
              this.isConnected = true;
              if (parsed.path === '/') {
                onUpdateCallback(parsed.data);
              } else {
                syncNow();
              }
            }
          } catch (err) {}
        });

        es.addEventListener('patch', () => {
          this.isConnected = true;
          syncNow();
        });

        es.onerror = () => {
          es.close();
        };

        this.eventSources['spots'] = es;
      }
    } catch (e) {
      console.warn('[Firebase SSE error]:', e);
    }
  }

  /**
   * Envía un comando a Firebase para que el Tótem imprima un ticket físico
   */
  async triggerTotemPrint(spotNumber = '06') {
    const newId = `ET-${Math.floor(10000 + Math.random() * 90000)}`;
    const ticketPayload = {
      id: `#${newId}`,
      spot: spotNumber,
      entryTime: Date.now(),
      status: 'UNPAID',
      hourlyRate: 20.00,
      totalDue: 20.00,
      paidAt: null,
      exitDeadline: null,
      totalPaid: 0.00
    };

    try {
      // 1. Guardar ticket en /parking/tickets/
      await fetch(this.getNodeUrl(`/parking/tickets/${newId}`), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify(ticketPayload)
      });

      // 2. Disparar comando al tótem en /parking/commands/print_ticket
      await fetch(this.getNodeUrl('/parking/commands/print_ticket'), {
        method: 'PUT',
        headers: { 'Content-Type': 'application/json' },
        body: JSON.stringify({
          trigger: true,
          ticketId: newId,
          ticketData: ticketPayload,
          timestamp: Date.now()
        })
      });

      console.log('[Firebase] Comando de impresión enviado al tótem para ticket:', newId);
      return ticketPayload;
    } catch (e) {
      console.warn('[Firebase] Error al enviar comando de impresión:', e);
      return ticketPayload;
    }
  }
}

// Instancia global
window.firebaseParking = new FirebaseParkingService();
