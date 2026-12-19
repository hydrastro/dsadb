#include "db.h"
#include "db_arrow.h"

int main(void)
{
    db_config_t config;
    db_config_init(&config);
    return config.batch_rows == 0;
}
