import java.math.BigDecimal;
import java.math.RoundingMode;

/*
	Prints what Main.chip prints, from Java's StrictMath, which is fdlibm;
	expected.txt is its output: java tests/math/Reference.java > tests/math/expected.txt
	With an argument it prints every input and result, like Main.chip.
*/
public class Reference {
	static final int N = 1000;

	static long state, hash;
	static int count;
	static boolean verbose;
	static String name;

	static long next() {
		long x = state;
		x ^= x >>> 12;
		x ^= x << 25;
		x ^= x >>> 27;
		state = x;
		return x * 0x2545f4914f6cdd1dL;
	}

	static double uniform() {
		return (double) (next() >>> 11) * 0x1.0p-53;
	}

	static double ranged(int low, int high) {
		double u = uniform();
		int e = (int) (((next() >> 8) & 0xffff) % (high - low)) + low;
		return (2.0 * u - 1.0) * Math.scalb(1.0, e);
	}

	static double random() {
		return Double.longBitsToDouble(next());
	}

	static double typical(int i) {
		switch (i % 8) {
			case 0: return i * 0.123456789 - 3000.0;
			case 1: return (i % 1000) * 0.0015707963267948966;
			case 2: return 1.0 / (i + 1.0);
			case 3: return (long) i * i * 0.731 + 0.5;
			case 4: return (i % 97) * 1.5707963267948966 + (i % 13) * 0.0000001;
			case 5: return -i * 0.0371;
			case 6: return i * 77.77;
		}
		return 1.0 + i * 0.000000000001;
	}

	static double bits(long b) {
		return Double.longBitsToDouble(b);
	}

	static final double[] SPECIAL = {
		0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.0, -2.0, 3.0, -3.0,
		Double.POSITIVE_INFINITY, Double.NEGATIVE_INFINITY, Double.NaN,
		bits(0x7fefffffffffffffL), -bits(0x7fefffffffffffffL), bits(0x0010000000000000L),
		bits(1L), -bits(1L), bits(0x000fffffffffffffL), Math.PI, -Math.PI / 2.0,
		bits(0x3ff0000000000001L), bits(0x3fefffffffffffffL),
		9007199254740992.0, -9007199254740994.0, 2147483648.5,
		bits(0x43f0000000000001L), -bits(0x7e37e43c8800759cL), bits(0x01a56e1fc2f8f359L),
		bits(0x40862e42fefa39efL), -bits(0x40874910d52d3051L), 0.75, -10.5,
		bits(0x44b52d02c7e14af6L), bits(0x4002d97c7f3321d2L), 10000000000.0, -bits(0x3e40000000000000L),
	};

	static String hex(double x) {
		return String.format("%016x", Double.doubleToLongBits(x));
	}

	static void begin(String n) {
		name = n;
		hash = 0x6a09e667f3bcc908L;
		count = 0;
	}

	static void add(double r) {
		hash = (hash ^ Double.doubleToLongBits(r)) * 0x100000001b3L;
		count++;
	}

	static void result(double x, double r) {
		add(r);
		if (verbose) System.out.println(name + " " + hex(x) + " " + hex(r));
	}

	static void result(double x, double y, double r) {
		add(r);
		if (verbose) System.out.println(name + " " + hex(x) + " " + hex(y) + " " + hex(r));
	}

	static void end() {
		if (!verbose) System.out.println(name + " " + count + " " + String.format("%016x", hash));
	}

	// halves away from 0, like Math.round in Main.chip
	static double round(double x) {
		if (Double.isNaN(x) || Double.isInfinite(x)) return x;
		return Math.copySign(new BigDecimal(x).setScale(0, RoundingMode.HALF_UP).doubleValue(), x);
	}

	static double apply(int f, double x) {
		switch (f) {
			case 0: return StrictMath.sin(x);
			case 1: return StrictMath.cos(x);
			case 2: return StrictMath.tan(x);
			case 3: return StrictMath.asin(x);
			case 4: return StrictMath.acos(x);
			case 5: return StrictMath.atan(x);
			case 6: return StrictMath.exp(x);
			case 7: return StrictMath.log(x);
			case 8: return StrictMath.log10(x);
			case 9: return StrictMath.sqrt(x);
			case 10: return StrictMath.floor(x);
			case 11: return StrictMath.ceil(x);
			case 12: return round(x);
		}
		return x;
	}

	static final String[] NAMES = {"sin", "cos", "tan", "asin", "acos", "atan", "exp", "log", "log10", "sqrt", "floor", "ceil", "round", "bits"};

	public static void main(String[] args) {
		verbose = args.length > 0;
		state = 0x123456789abcdefL;

		for (int f = 0; f <= 13; f++) {
			boolean positive = f >= 7 && f <= 9;

			begin(NAMES[f] + " typical");
			for (int i = 0; i < 2 * N; i++) {
				double x = typical(i);
				if (positive) x = Math.abs(x);
				result(x, apply(f, x));
			}
			end();

			begin(NAMES[f] + " random");
			for (int i = 0; i < N; i++) {
				double x = random();
				result(x, apply(f, x));
			}
			end();

			begin(NAMES[f] + " ranged");
			for (int i = 0; i < N; i++) {
				double x;
				if (f == 3 || f == 4) x = 2.0 * uniform() - 1.0;
				else if (f == 6) x = ranged(-30, 10);
				else x = ranged(-40, 80);
				if (positive) x = Math.abs(x);
				result(x, apply(f, x));
			}
			end();

			begin(NAMES[f] + " special");
			for (double x : SPECIAL) result(x, apply(f, x));
			end();
		}

		begin("atan2 typical");
		for (int i = 0; i < 2 * N; i++) {
			double y = typical(i), x = typical(i + 7) - 1.0;
			result(y, x, StrictMath.atan2(y, x));
		}
		end();
		begin("atan2 random");
		for (int i = 0; i < N; i++) {
			double y = random(), x = random();
			result(y, x, StrictMath.atan2(y, x));
		}
		end();
		begin("atan2 special");
		for (double y : SPECIAL) for (double x : SPECIAL) result(y, x, StrictMath.atan2(y, x));
		end();

		begin("pow typical");
		for (int i = 0; i < N; i++) {
			double x = 4.0 * uniform(), y = 80.0 * uniform() - 40.0;
			result(x, y, StrictMath.pow(x, y));
		}
		end();
		begin("pow integer");
		for (int i = 0; i < N; i++) {
			double x = 6.0 * uniform() - 3.0, y = (double) (((next() >> 8) & 0xffff) % 121 - 60);
			result(x, y, StrictMath.pow(x, y));
		}
		end();
		begin("pow near one");
		for (int i = 0; i < N; i++) {
			double x = 1.0 + ranged(-40, -19), y = ranged(20, 50);
			result(x, y, StrictMath.pow(x, y));
		}
		end();
		begin("pow random");
		for (int i = 0; i < N; i++) {
			double x = random(), y = random();
			result(x, y, StrictMath.pow(x, y));
		}
		end();
		begin("pow ranged");
		for (int i = 0; i < N; i++) {
			double x = Math.abs(ranged(-40, 80)), y = ranged(-40, 10);
			result(x, y, StrictMath.pow(x, y));
		}
		end();
		begin("pow special");
		for (double x : SPECIAL) for (double y : SPECIAL) result(x, y, StrictMath.pow(x, y));
		end();
	}
}
