/*
 * Copyright (c) 2011 Sveriges Television AB <info@casparcg.com>
 *
 * This file is part of CasparCG (www.casparcg.com).
 *
 * CasparCG is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * CasparCG is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with CasparCG. If not, see <http://www.gnu.org/licenses/>.
 *
 * Author: Robert Nagy, ronag89@gmail.com
 */

#include "StdAfx.h"

#include "decklink.h"
#include "util/util.h"

#include "consumer/decklink_consumer.h"
#include "producer/decklink_producer.h"

#include <core/consumer/frame_consumer.h>
#include <core/producer/frame_producer.h>

#include <protocol/amcp/amcp_command_context.h>
#include <protocol/amcp/amcp_command_repository_wrapper.h>

#include <cmath>
#include <sstream>

#include "decklink_api.h"

namespace caspar { namespace decklink {

std::wstring get_version()
{
    std::wstring ver = L"Not found";

    struct co_init init;

    try {
        ver = decklink::version(create_iterator());
    } catch (...) {
    }

    return ver;
}

struct device_info
{
    int          index; // 1-based: el valor que acepta "PLAY ... DECKLINK DEVICE <n>"
    std::wstring model;
    int64_t      persistent_id;
};

// Lanza si no se puede crear el iterador (p. ej. Desktop Video no instalado); sin tarjetas devuelve vacio.
std::vector<device_info> list_devices()
{
    std::vector<device_info> devices;

    struct co_init init;

    auto       pDecklinkIterator = create_iterator();
    IDeckLink* decklink;
    for (int n = 1; pDecklinkIterator->Next(&decklink) == S_OK; ++n) {
        auto decklink_com = wrap_raw<com_ptr>(decklink);
        auto attributes   = iface_cast<IDeckLinkProfileAttributes>(decklink_com);

        int64_t id = 0;
        attributes->GetInt(BMDDeckLinkPersistentID, &id);

        devices.push_back({n, get_model_name(decklink), id});
        decklink->Release();
    }

    return devices;
}

std::vector<std::wstring> device_list()
{
    std::vector<std::wstring> devices;

    try {
        for (const auto& device : list_devices()) {
            devices.push_back(device.model + L" [" + std::to_wstring(device.index) + L"] (" +
                              std::to_wstring(device.persistent_id) + L")");
        }
    } catch (...) {
    }

    return devices;
}

// DECKLINK LIST: una linea por tarjeta, '<indice> "<modelo>" <persistentId>', como NDI LIST. Sin tarjetas, solo la
// cabecera y la linea vacia final; si el API de DeckLink no esta disponible, 501.
std::wstring list_command(protocol::amcp::command_context& ctx)
{
    try {
        std::wstringstream reply;
        reply << L"200 DECKLINK LIST OK\r\n";
        for (const auto& device : list_devices()) {
            std::wstring model = device.model;
            for (auto& c : model) {
                if (c == L'"') {
                    c = L'\'';
                }
            }
            reply << device.index << L" \"" << model << L"\" " << device.persistent_id << L"\r\n";
        }
        reply << L"\r\n";
        return reply.str();
    } catch (...) {
        return L"501 DECKLINK LIST FAILED\r\n";
    }
}

// Identificadores de estado de entrada que la cabecera de API 11.0 del fork no declara (SDK 14+). Son FourCC y el
// driver Desktop Video 14.2.1 los entiende (comprobado en mosaic7 con decklink-status).
static const BMDDeckLinkStatusID kStatusDetectedFormatFlags    = static_cast<BMDDeckLinkStatusID>(0x64766666); // 'dvff'
static const BMDDeckLinkStatusID kStatusDetectedFieldDominance = static_cast<BMDDeckLinkStatusID>(0x64766664); // 'dvfd'
static const BMDDeckLinkStatusID kStatusDetectedColorspace     = static_cast<BMDDeckLinkStatusID>(0x6473636C); // 'dscl'
static const BMDDeckLinkStatusID kStatusDetectedDynamicRange   = static_cast<BMDDeckLinkStatusID>(0x64736472); // 'dsdr'
static const BMDDeckLinkStatusID kStatusDetectedSdiLink        = static_cast<BMDDeckLinkStatusID>(0x64736C63); // 'dslc'

static std::wstring fourcc_text(int64_t v)
{
    std::wstring s;
    for (int shift = 24; shift >= 0; shift -= 8) {
        wchar_t c = static_cast<wchar_t>((v >> shift) & 0xFF);
        s += (c >= 32 && c < 127) ? c : L'?';
    }
    return s;
}

// Etiqueta del modo detectado: "1080i50", "1080p25", "576i50", "486i59.94" (en entrelazado, la cadencia de campo).
static std::wstring mode_label(long height, double fps, bool interlaced)
{
    double rate = interlaced ? fps * 2.0 : fps;
    std::wstringstream s;
    s << height << (interlaced ? L"i" : L"p");
    if (std::abs(rate - std::round(rate)) < 0.005) {
        s << static_cast<int>(std::lround(rate));
    } else {
        s.setf(std::ios::fixed);
        s.precision(2);
        s << rate;
    }
    return s.str();
}

// DECKLINK STATUS <n>: estado de la ENTRADA de la tarjeta n (indice 1-based, el mismo que DECKLINK LIST), tal cual lo ve
// el driver y no como esta configurado el canal de CasparCG: si entra 1080i50 y el canal es 1080p25, aqui sale 1080i50.
// Solo lectura: IDeckLinkStatus no abre la entrada, asi que funciona aunque CasparCG la tenga abierta. Una sola linea
// JSON tras '200 DECKLINK STATUS OK'; las claves que el driver no informa (p. ej. sin senal) no aparecen.
std::wstring status_command(protocol::amcp::command_context& ctx)
{
    int64_t wanted = 0;
    try {
        wanted = std::stoll(ctx.parameters.at(0));
    } catch (...) {
        return L"402 DECKLINK STATUS ERROR\r\n";
    }

    try {
        struct co_init init;

        auto       pDecklinkIterator = create_iterator();
        IDeckLink* decklink;
        for (int n = 1; pDecklinkIterator->Next(&decklink) == S_OK; ++n) {
            auto decklink_com = wrap_raw<com_ptr>(decklink, true);

            // Como "PLAY ... DECKLINK DEVICE <n>": n es el indice 1-based o el persistentId de la tarjeta.
            int64_t persistent = 0;
            iface_cast<IDeckLinkProfileAttributes>(decklink_com)->GetInt(BMDDeckLinkPersistentID, &persistent);
            if (n != wanted && !(persistent != 0 && persistent == wanted)) {
                continue;
            }

            // QueryInterface directo: iface_cast deja el puntero sin inicializar si la interfaz no existe.
            IDeckLinkStatus* status_raw = nullptr;
            if (decklink->QueryInterface(IID_IDeckLinkStatus, reinterpret_cast<void**>(&status_raw)) != S_OK || !status_raw) {
                return L"501 DECKLINK STATUS FAILED\r\n";
            }
            auto status = wrap_raw<com_iface_ptr>(status_raw, true);

            IDeckLinkInput* input_raw = nullptr;
            decklink->QueryInterface(IID_IDeckLinkInput, reinterpret_cast<void**>(&input_raw));
            com_iface_ptr<IDeckLinkInput> input;
            if (input_raw) {
                input = wrap_raw<com_iface_ptr>(input_raw, true);
            }

            std::wstring model = get_model_name(decklink);
            for (auto& c : model) {
                if (c == L'"' || c == L'\\') {
                    c = L'\'';
                }
            }

            std::wstringstream json;
            json << L"{\"device\":" << n << L",\"model\":\"" << model << L"\",\"persistentId\":" << persistent;

            bool locked = false;
            if (status->GetFlag(bmdDeckLinkStatusVideoInputSignalLocked, &locked) == S_OK) {
                json << L",\"signalLocked\":" << (locked ? L"true" : L"false");
            }

            int64_t busy = 0;
            if (status->GetInt(bmdDeckLinkStatusBusy, &busy) == S_OK) {
                json << L",\"busy\":[";
                bool first = true;
                if (busy & bmdDeviceCaptureBusy) {
                    json << L"\"capture\"";
                    first = false;
                }
                if (busy & bmdDevicePlaybackBusy) {
                    json << (first ? L"" : L",") << L"\"playback\"";
                }
                json << L"]";
            }

            int64_t mode = 0;
            if (status->GetInt(bmdDeckLinkStatusDetectedVideoInputMode, &mode) == S_OK) {
                json << L",\"modeCode\":\"" << fourcc_text(mode) << L"\"";
                if (input) {
                    IDeckLinkDisplayMode* display_mode = nullptr;
                    if (input->GetDisplayMode(static_cast<BMDDisplayMode>(mode), &display_mode) == S_OK && display_mode) {
                        BMDTimeValue duration = 0;
                        BMDTimeScale scale    = 0;
                        display_mode->GetFrameRate(&duration, &scale);
                        double fps        = duration > 0 ? static_cast<double>(scale) / static_cast<double>(duration) : 0.0;
                        auto   dominance  = display_mode->GetFieldDominance();
                        bool   interlaced = dominance == bmdLowerFieldFirst || dominance == bmdUpperFieldFirst;
                        json << L",\"width\":" << display_mode->GetWidth() << L",\"height\":" << display_mode->GetHeight()
                             << L",\"fps\":" << fps << L",\"interlaced\":" << (interlaced ? L"true" : L"false")
                             << L",\"fieldOrder\":\""
                             << (dominance == bmdUpperFieldFirst ? L"tff" : dominance == bmdLowerFieldFirst ? L"bff" : L"progressive")
                             << L"\",\"mode\":\"" << mode_label(display_mode->GetHeight(), fps, interlaced) << L"\"";
                        display_mode->Release();
                    }
                }
            }

            int64_t flags = 0;
            if (status->GetInt(kStatusDetectedFormatFlags, &flags) == S_OK) {
                json << L",\"chroma\":\"" << ((flags & bmdDetectedVideoInputRGB444) ? L"444" : L"422") << L"\"";
                // 1<<3 = 12 bits, 1<<4 = 10 bits, 1<<5 = 8 bits (SDK 14+).
                int bits = (flags & (1 << 3)) ? 12 : (flags & (1 << 4)) ? 10 : (flags & (1 << 5)) ? 8 : 0;
                if (bits > 0) {
                    json << L",\"bitDepth\":" << bits;
                }
            }

            int64_t value = 0;
            if (status->GetInt(kStatusDetectedColorspace, &value) == S_OK) {
                json << L",\"colorSpace\":\""
                     << (value == bmdColorspaceRec709 ? L"rec709" : value == bmdColorspaceRec601 ? L"rec601"
                         : value == bmdColorspaceRec2020 ? L"rec2020" : fourcc_text(value))
                     << L"\"";
            }
            if (status->GetInt(kStatusDetectedDynamicRange, &value) == S_OK) {
                json << L",\"dynamicRange\":\""
                     << (value == bmdDynamicRangeSDR ? L"sdr" : value == bmdDynamicRangeHDRStaticPQ ? L"pq"
                         : value == bmdDynamicRangeHDRStaticHLG ? L"hlg" : L"unknown")
                     << L"\"";
            }
            if (status->GetInt(kStatusDetectedSdiLink, &value) == S_OK) {
                json << L",\"sdiLink\":\""
                     << (value == bmdLinkConfigurationSingleLink ? L"single" : value == bmdLinkConfigurationDualLink ? L"dual"
                         : value == bmdLinkConfigurationQuadLink ? L"quad" : fourcc_text(value))
                     << L"\"";
            }

            json << L"}";
            // Mismo formato que DECKLINK LIST (200 + datos + linea vacia final): asi lo lee el cliente de Titania.
            return L"200 DECKLINK STATUS OK\r\n" + json.str() + L"\r\n\r\n";
        }

        return L"401 DECKLINK STATUS ERROR\r\n"; // tarjeta inexistente
    } catch (...) {
        return L"501 DECKLINK STATUS FAILED\r\n";
    }
}

void init(const core::module_dependencies& dependencies)
{
    dependencies.consumer_registry->register_consumer_factory(L"Decklink Consumer", create_consumer);
    dependencies.consumer_registry->register_preconfigured_consumer_factory(L"decklink", create_preconfigured_consumer);
    dependencies.producer_registry->register_producer_factory(L"Decklink Producer", create_producer);
    dependencies.command_repository->register_command(L"Query Commands", L"DECKLINK LIST", list_command, 0);
    dependencies.command_repository->register_command(L"Query Commands", L"DECKLINK STATUS", status_command, 1);

    auto devices = device_list();
    if (!devices.empty()) {
        CASPAR_LOG(info) << L"Decklink devices found:";
        for (const auto& device : devices) {
            CASPAR_LOG(info) << L" - " << device;
        }
    }
}

}} // namespace caspar::decklink
