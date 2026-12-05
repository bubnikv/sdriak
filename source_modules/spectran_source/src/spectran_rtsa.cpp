#include "spectran_session.h"

#include <aaroniartsaapi.h>

#include <algorithm>
#include <cmath>
#include <codecvt>
#include <iterator>
#include <locale>
#include <stdexcept>

namespace spectran {
    namespace {
        void check(AARTSAAPI_Result result, const char* operation) {
            if (result != AARTSAAPI_OK) {
                throw std::runtime_error(std::string(operation) + " (RTSA error " + std::to_string(static_cast<uint32_t>(result)) + ")");
            }
        }

        struct Device {
            Device(AARTSAAPI_Handle& api, const std::wstring& serial) : api(api) {
                check(AARTSAAPI_OpenDevice(&api, &handle, L"spectranv6/raw", serial.c_str()), "Could not open the Spectran");
            }

            ~Device() {
                if (started) { AARTSAAPI_StopDevice(&handle); }
                if (connected) { AARTSAAPI_DisconnectDevice(&handle); }
                AARTSAAPI_CloseDevice(&api, &handle);
            }

            AARTSAAPI_Config root() {
                AARTSAAPI_Config root{};
                check(AARTSAAPI_ConfigRoot(&handle, &root), "Could not read the Spectran configuration");
                return root;
            }

            AARTSAAPI_Handle& api;
            AARTSAAPI_Device handle{};
            bool connected = false;
            bool started = false;
        };

        class RtsaBackend final : public Backend {
        public:
            RtsaBackend() {
                check(AARTSAAPI_Init(AARTSAAPI_MEMORY_MEDIUM), "Could not initialize the RTSA SDK");
                const auto result = AARTSAAPI_Open(&m_api);
                if (result != AARTSAAPI_OK) {
                    AARTSAAPI_Shutdown();
                    check(result, "Could not open the RTSA SDK");
                }
            }

            ~RtsaBackend() override {
                stop();
                AARTSAAPI_Close(&m_api);
                AARTSAAPI_Shutdown();
            }

            std::vector<DeviceInfo> scan() override {
                check(AARTSAAPI_RescanDevices(&m_api, 2000), "Could not scan for Spectran devices");
                std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
                std::vector<DeviceInfo> found;
                for (int index = 0;; ++index) {
                    AARTSAAPI_DeviceInfo info = {sizeof(AARTSAAPI_DeviceInfo)};
                    if (AARTSAAPI_EnumDevice(&m_api, L"spectranv6", index, &info) != AARTSAAPI_OK) { break; }
                    if (info.ready) { found.push_back({converter.to_bytes(info.serialNumber), info.serialNumber}); }
                }
                return found;
            }

            std::vector<Rate> rates(const std::wstring& serial) override {
                Device device(m_api, serial);
                auto root = device.root();
                AARTSAAPI_Config clock{};
                AARTSAAPI_ConfigInfo info = {sizeof(AARTSAAPI_ConfigInfo)};
                check(AARTSAAPI_ConfigFind(&device.handle, &root, &clock, L"device/receiverclock"), "Could not find Spectran receiver clocks");
                check(AARTSAAPI_ConfigGetInfo(&device.handle, &clock, &info), "Could not read Spectran receiver clocks");

                constexpr double clocks[] = {92160000, 122880000, 184320000, 245760000};
                constexpr const wchar_t* clockSettings[] = {L"92MHz", L"122MHz", L"184MHz", L"245MHz"};
                constexpr int divisors[] = {512, 256, 128, 64, 32, 16, 8, 4, 2, 1};
                constexpr const wchar_t* decimationSettings[] = {
                    L"1 / 512", L"1 / 256", L"1 / 128", L"1 / 64", L"1 / 32", L"1 / 16", L"1 / 8", L"1 / 4", L"1 / 2", L"Full"
                };
                std::vector<Rate> available;
                for (size_t i = 0; i < std::size(clocks); ++i) {
                    if ((info.disabledOptions >> i) & 1) { continue; }
                    for (size_t j = 0; j < std::size(divisors); ++j) {
                        available.push_back({clocks[i], divisors[j], clockSettings[i], decimationSettings[j]});
                    }
                }
                std::sort(available.begin(), available.end(), [](const Rate& left, const Rate& right) {
                    if (left.hz() != right.hz()) { return left.hz() < right.hz(); }
                    return left.clockHz < right.clockHz;
                });
                return available;
            }

            RefBounds start(const std::wstring& serial, const Rate& rate, const Settings& settings,
                            const std::function<bool()>& cancelled) override {
                m_device = std::make_unique<Device>(m_api, serial);
                if (cancelled()) { return m_bounds; }
                m_root = m_device->root();
                setString(L"device/receiverchannel", L"Rx1", "Could not select Spectran Rx1");
                setString(L"device/outputformat", L"iq", "Could not select Spectran IQ output");
                setString(L"device/receiverclock", rate.clockSetting, "Could not set the Spectran receiver clock");
                setString(L"main/decimation", rate.decimationSetting, "Could not set Spectran decimation");
                setString(L"calibration/rffilter", L"Auto Extended");
                apply(settings);
                if (cancelled()) { return m_bounds; }
                check(AARTSAAPI_ConnectDevice(&m_device->handle), "Could not connect the Spectran");
                m_device->connected = true;
                if (cancelled()) { return m_bounds; }
                check(AARTSAAPI_StartDevice(&m_device->handle), "Could not start the Spectran");
                m_device->started = true;
                return m_bounds;
            }

            RefBounds apply(const Settings& settings) override {
                constexpr const wchar_t* compression[] = {L"auto", L"raw", L"compressed"};
                constexpr const wchar_t* gainModes[] = {L"manual", L"peak", L"power"};
                const auto old = m_settings;
                if (!old || old->compression != settings.compression) {
                    setString(L"device/usbcompression", compression[static_cast<size_t>(settings.compression)]);
                }
                if (!old || old->gainMode != settings.gainMode) {
                    setString(L"device/gaincontrol", gainModes[static_cast<size_t>(settings.gainMode)]);
                }
                if (!old || old->frequency != settings.frequency) {
                    setFloat(L"main/centerfreq", settings.frequency, "Could not tune the Spectran");
                }
                const bool ampsChanged = !old || old->amp != settings.amp || old->preamp != settings.preamp;
                if (ampsChanged) {
                    constexpr const wchar_t* amps[] = {L"None", L"Amp", L"Preamp", L"Both"};
                    setString(L"calibration/preamp", amps[settings.amp + 2 * settings.preamp]);
                    m_bounds = readReferenceBounds();
                }
                if (ampsChanged || !old || old->refLevel != settings.refLevel) {
                    setFloat(L"main/reflevel", std::clamp(settings.refLevel, m_bounds.minimum, m_bounds.maximum));
                }
                m_settings = settings;
                return m_bounds;
            }

            std::optional<Packet> nextPacket() override {
                AARTSAAPI_Packet packet = {sizeof(AARTSAAPI_Packet)};
                const auto result = AARTSAAPI_GetPacket(&m_device->handle, 0, 0, &packet);
                if (result == AARTSAAPI_EMPTY) { return std::nullopt; }
                check(result, "Could not receive Spectran IQ");
                return Packet{packet.fp32, packet.num > 0 ? static_cast<size_t>(packet.num) : 0};
            }

            void consumePacket() override {
                check(AARTSAAPI_ConsumePackets(&m_device->handle, 0, 1), "Could not consume the Spectran IQ packet");
            }

            void stop() noexcept override {
                m_device.reset();
                m_settings.reset();
                m_bounds = {};
            }

        private:
            void setString(const wchar_t* name, const wchar_t* value, const char* operation = nullptr) {
                AARTSAAPI_Config item{};
                auto result = AARTSAAPI_ConfigFind(&m_device->handle, &m_root, &item, name);
                if (result == AARTSAAPI_OK) { result = AARTSAAPI_ConfigSetString(&m_device->handle, &item, value); }
                if (operation) { check(result, operation); }
            }

            void setFloat(const wchar_t* name, double value, const char* operation = nullptr) {
                AARTSAAPI_Config item{};
                auto result = AARTSAAPI_ConfigFind(&m_device->handle, &m_root, &item, name);
                if (result == AARTSAAPI_OK) { result = AARTSAAPI_ConfigSetFloat(&m_device->handle, &item, value); }
                if (operation) { check(result, operation); }
            }

            RefBounds readReferenceBounds() {
                AARTSAAPI_Config item{};
                AARTSAAPI_ConfigInfo info = {sizeof(AARTSAAPI_ConfigInfo)};
                if (AARTSAAPI_ConfigFind(&m_device->handle, &m_root, &item, L"main/reflevel") != AARTSAAPI_OK
                    || AARTSAAPI_ConfigGetInfo(&m_device->handle, &item, &info) != AARTSAAPI_OK) { return {}; }
                RefBounds bounds{static_cast<float>(info.minValue), static_cast<float>(info.maxValue), static_cast<float>(info.stepValue)};
                if (!std::isfinite(bounds.minimum) || !std::isfinite(bounds.maximum) || bounds.minimum >= bounds.maximum) { return {}; }
                if (!std::isfinite(bounds.step) || bounds.step <= 0.0f) { bounds.step = 0.5f; }
                return bounds;
            }

            AARTSAAPI_Handle m_api{};
            std::unique_ptr<Device> m_device;
            AARTSAAPI_Config m_root{};
            std::optional<Settings> m_settings;
            RefBounds m_bounds;
        };
    }

    std::unique_ptr<Backend> openRtsaBackend() { return std::make_unique<RtsaBackend>(); }
}
