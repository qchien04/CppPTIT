#include <stdio.h>
#include <math.h>
#include <string.h>

#define WIDTH 40
#define HEIGHT 20

void drawDonut() {
    char screen[HEIGHT][WIDTH];
    memset(screen, ' ', sizeof(screen));

    double A = 0, B = 0;
    double theta_spacing = 0.07;
    double phi_spacing = 0.02;
    double R1 = 1;  // bán kính v?ng tr?n nh? (?ng)
    double R2 = 2;  // bán kính v?ng tr?n l?n
    double K2 = 5;  // kho?ng cách t? màn h?nh t?i h?nh chi?u
    double K1 = WIDTH * K2 * 3 / (8 * (R1 + R2));

    for (double theta = 0; theta < 2 * M_PI; theta += theta_spacing) {
        for (double phi = 0; phi < 2 * M_PI; phi += phi_spacing) {
            double cosTheta = cos(theta);
            double sinTheta = sin(theta);
            double cosPhi = cos(phi);
            double sinPhi = sin(phi);

            double circlex = R2 + R1 * cosTheta;
            double circley = R1 * sinTheta;

            double x = circlex * (cos(B) * cosPhi + sin(A) * sin(B) * sinPhi) - circley * cos(A) * sin(B);
            double y = circlex * (sin(B) * cosPhi - sin(A) * cos(B) * sinPhi) + circley * cos(A) * cos(B);
            double z = K2 + cos(A) * circlex * sinPhi + circley * sin(A);
            double ooz = 1 / z;

            int xp = (int)(WIDTH / 2 + K1 * ooz * x);
            int yp = (int)(HEIGHT / 2 - K1 * ooz * y);

            if (xp >= 0 && xp < WIDTH && yp >= 0 && yp < HEIGHT) {
                screen[yp][xp] = '#';
            }
        }
    }

    // Hi?n th? màn h?nh
    for (int i = 0; i < HEIGHT; i++) {
        for (int j = 0; j < WIDTH; j++) {
            putchar(screen[i][j]);
        }
        putchar('\n');
    }
}

int main() {
    drawDonut();
    return 0;
}

