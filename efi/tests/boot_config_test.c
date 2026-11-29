#include <assert.h>
#include <string.h>
#include "../boot_config.h"

#define LOADER "\\EFI\\BOOT\\BOOTX64.EFI"
#define BASE "loader=" LOADER "\n"
#define BAD(text) { text, sizeof(text) - 1 }

static void expect_text(const uint16_t *actual, size_t capacity, const char *text)
{
    size_t i, length = strlen(text);
    assert(length < capacity);
    for (i = 0; i < length; ++i)
        assert(actual[i] == (unsigned char)text[i]);
    for (; i < capacity; ++i)
        assert(actual[i] == 0);
}

static void reject(const char *data, size_t size)
{
    cmp_boot_config config;
    const unsigned char *bytes = (const unsigned char *)&config;
    size_t i;
    memset(&config, 0xa5, sizeof(config));
    assert(cmp_boot_config_parse(data, size, &config) == -1);
    for (i = 0; i < sizeof(config); ++i)
        assert(bytes[i] == 0);
}

static void test_success(void)
{
    static const struct {
        const char *text;
        const char *options;
        size_t options_bytes;
    } cases[] = {
        { BASE, "", 0 },
        { "loader=" LOADER, "", 0 },
        { "# boot\r\n\r\nloader=" LOADER "\r\n", "", 0 },
        { "\xef\xbb\xbf \t# 中文注释\r\n\tloader \t= \t" LOADER " \t\r\n", "", 0 },
        { " loader=" LOADER "\n \t\n\t# comment\n", "", 0 },
        { "loader=" LOADER "\r", "", 0 },
        { BASE "options \t=a\tb\n", "a\tb", 8 },
        { BASE "#\xff\x80\n", "", 0 },
        { BASE "options=root=UUID=abc quiet\n", "root=UUID=abc quiet", 40 },
        { "options=a=b==c\r\nloader=" LOADER "\r\n", "a=b==c", 14 },
        { BASE "options=", "", 2 },
        { BASE "options=\n", "", 2 },
        { BASE "options=\r\n", "", 2 },
        { BASE "options==\n", "=", 4 },
        { BASE "options=  a=b # literal  ", "  a=b # literal  ", 36 },
        { "\n# comment=ignored\n" BASE "\n# final comment", "", 0 }
    };
    cmp_boot_config config;
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        memset(&config, 0xa5, sizeof(config));
        assert(cmp_boot_config_parse(cases[i].text, strlen(cases[i].text), &config) == 0);
        expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1, LOADER);
        expect_text(config.options, CMP_BOOT_OPTIONS_MAX + 1, cases[i].options);
        assert(config.options_bytes == cases[i].options_bytes);
    }
    assert(cmp_boot_config_parse("loader=\\a", sizeof("loader=\\a") - 1, &config) == 0);
    expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1, "\\a");
    assert(cmp_boot_config_parse("loader=\\EFI\\my loader=v1.efi",
                               sizeof("loader=\\EFI\\my loader=v1.efi") - 1, &config) == 0);
    expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1, "\\EFI\\my loader=v1.efi");
}

static void test_rejections(void)
{
    static const struct {
        const char *text;
        size_t size;
    } cases[] = {
        BAD(""), BAD("\n\r\n"), BAD("# only a comment\n"),
        BAD("options=quiet\n"), BAD("options=\n"),
        BAD(BASE "unknown=1\n"), BAD("unknown=1\n" BASE),
        BAD(BASE "loader=" LOADER "\n"),
        BAD(BASE "loader=\\other.efi\n"),
        BAD(BASE "options=\noptions=\n"),
        BAD(BASE "options=one\noptions=two\n"),
        BAD("options=one\noptions=two\n" BASE),
        BAD("Loader=" LOADER "\n"), BAD(BASE "Options=x\n"),
        BAD(BASE "options\n"), BAD(BASE "=value\n"),
        BAD(BASE "options=a\rb\n"),
        BAD(BASE "\r\r\n"), BAD(BASE "options=a\0b\n"),
        BAD("loader=\n"), BAD("loader=\\\n"),
        BAD("loader=EFI\\BOOT\\BOOTX64.EFI\n"),
        BAD("loader=/EFI/BOOT/BOOTX64.EFI\n"),
        BAD("loader=C:\\EFI\\BOOT\\BOOTX64.EFI\n"),
        BAD("loader=fs0:\\EFI\\BOOT\\BOOTX64.EFI\n"),
        BAD("loader=\\.\n"), BAD("loader=\\..\n"),
        BAD("loader=\\.\\boot.efi\n"), BAD("loader=\\..\\boot.efi\n"),
        BAD("loader=\\EFI\\.\\boot.efi\n"), BAD("loader=\\EFI\\..\\boot.efi\n"),
        BAD("loader=\\EFI\\.\n"), BAD("loader=\\EFI\\..\n"),
        BAD("loader=\\\\server\\boot.efi\n"),
        BAD("loader=\\EFI\\\\boot.efi\n"), BAD("loader=\\EFI\\\n"),
        BAD("loader=\\EFI.\\boot.efi\n"), BAD("loader=\\EFI \\boot.efi\n"),
        BAD("loader=\\EFI\\boot.efi.\n"), BAD("loader=\\EFI\\bad\tname.efi\n")
    };
    static const char forbidden[] = "/:*?\"<>|";
    char path[] = "loader=\\EFI\\badXname.efi\n";
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        reject(cases[i].text, cases[i].size);
    for (i = 0; i < sizeof(forbidden) - 1; ++i) {
        path[sizeof("loader=\\EFI\\bad") - 1] = forbidden[i];
        reject(path, sizeof(path) - 1);
    }
    reject(NULL, 0);
    reject(NULL, 1);
    assert(cmp_boot_config_parse(BASE, sizeof(BASE) - 1, NULL) == -1);
}

static void test_invalid_bytes(void)
{
    char options[] = BASE "options=x\n";
    char loader[] = "loader=\\EFI\\x.efi\n";
    cmp_boot_config config;
    unsigned int byte;
    for (byte = 0; byte <= 255; ++byte) {
        if (byte >= 0x20 && byte <= 0x7e)
            continue;
        if (byte == '\n' || byte == '\r' || byte == '\t')
            continue;
        options[sizeof(BASE "options=") - 1] = (char)byte;
        loader[sizeof("loader=\\EFI\\") - 1] = (char)byte;
        reject(options, sizeof(options) - 1);
        reject(loader, sizeof(loader) - 1);
    }
    for (byte = 0; byte <= 255; ++byte) {
        char comment[] = BASE "#x\n";
        comment[sizeof(BASE "#") - 1] = (char)byte;
        assert(cmp_boot_config_parse(comment, sizeof(comment) - 1, &config) == 0);
    }
    reject(BASE, sizeof(BASE));
}

static void test_length_boundaries(void)
{
    char data[CMP_BOOT_CONFIG_MAX + 1];
    char path[CMP_BOOT_LOADER_MAX + 2];
    char options[CMP_BOOT_OPTIONS_MAX + 2];
    cmp_boot_config config;
    size_t length, prefix;
    assert(CMP_BOOT_LOADER_MAX == 255);
    assert(CMP_BOOT_OPTIONS_MAX == 1023);
    assert(CMP_BOOT_CONFIG_MAX == 4096);
    for (length = CMP_BOOT_LOADER_MAX - 1; length <= CMP_BOOT_LOADER_MAX + 1; ++length) {
        memset(path, 'a', length);
        path[0] = '\\';
        path[length] = 0;
        memcpy(data, "loader=", 7);
        memcpy(data + 7, path, length);
        if (length > CMP_BOOT_LOADER_MAX) {
            reject(data, 7 + length);
        } else {
            assert(cmp_boot_config_parse(data, 7 + length, &config) == 0);
            expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1, path);
            assert(config.options_bytes == 0);
        }
    }
    prefix = sizeof(BASE "options=") - 1;
    for (length = CMP_BOOT_OPTIONS_MAX - 1; length <= CMP_BOOT_OPTIONS_MAX + 1; ++length) {
        memset(options, '=', length);
        options[length] = 0;
        memcpy(data, BASE "options=", prefix);
        memcpy(data + prefix, options, length);
        if (length > CMP_BOOT_OPTIONS_MAX) {
            reject(data, prefix + length);
        } else {
            assert(cmp_boot_config_parse(data, prefix + length, &config) == 0);
            expect_text(config.options, CMP_BOOT_OPTIONS_MAX + 1, options);
            assert(config.options_bytes == (length + 1) * sizeof(uint16_t));
        }
    }
    prefix = sizeof(BASE) - 1;
    memcpy(data, BASE, prefix);
    data[prefix] = '#';
    memset(data + prefix + 1, 'x', sizeof(data) - prefix - 1);
    for (length = CMP_BOOT_CONFIG_MAX - 1; length <= CMP_BOOT_CONFIG_MAX; ++length) {
        assert(cmp_boot_config_parse(data, length, &config) == 0);
        expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1, LOADER);
        expect_text(config.options, CMP_BOOT_OPTIONS_MAX + 1, "");
        assert(config.options_bytes == 0);
    }
    reject(data, sizeof(data));
    data[CMP_BOOT_CONFIG_MAX - 2] = '\r';
    data[CMP_BOOT_CONFIG_MAX - 1] = '\n';
    assert(cmp_boot_config_parse(data, CMP_BOOT_CONFIG_MAX, &config) == 0);
}

static void test_windows_loader(void)
{
    static const char *const inputs[] = {
        "loader=\\EFI\\Microsoft\\Boot\\bootmgfw.efi\n",
        "loader=\\EFI\\Microsoft\\Boot\\bootmgfw.efi\r\n",
        "loader=\\EFI\\Microsoft\\Boot\\bootmgfw.efi"
    };
    cmp_boot_config config;
    size_t i;
    for (i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i) {
        assert(cmp_boot_config_parse(inputs[i], strlen(inputs[i]), &config) == 0);
        expect_text(config.loader, CMP_BOOT_LOADER_MAX + 1,
                    "\\EFI\\Microsoft\\Boot\\bootmgfw.efi");
        expect_text(config.options, CMP_BOOT_OPTIONS_MAX + 1, "");
        assert(config.options_bytes == 0);
    }
}

int main(void)
{
    test_success();
    test_rejections();
    test_invalid_bytes();
    test_length_boundaries();
    test_windows_loader();
    return 0;
}
